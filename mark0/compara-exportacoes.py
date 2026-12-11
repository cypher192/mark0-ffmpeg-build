#!/usr/bin/env python3
"""
MARK0: confere se cada biblioteca nova do FFmpeg exporta tudo o que a da bytedeco exportava (as JNI da bytedeco
dependem desses nomes) e lista as DLLs/.so de que a nova depende, para achar dependência que não vai no JAR.

Uso: python3 compara-exportacoes.py <pasta antiga> <pasta nova> <ferramenta: objdump|nm|llvm-nm>
(objdump para DLL do Windows, nm para .so do Linux, llvm-nm para .dylib do mac)
Sai com código 1 se faltar algum símbolo.
"""
import os
import re
import subprocess
import sys

old, new, tool = sys.argv[1:4]


def exports(path):
    if tool == "objdump":
        txt = subprocess.run(["objdump", "-p", path], capture_output=True, text=True, check=True).stdout
        sec = txt.split("[Ordinal/Name Pointer] Table", 1)
        if len(sec) < 2:
            return set(), deps_pe(txt)
        # binutils até 2.4x: "[   0] swr_alloc"; 2.47: "[   0] +base[   1]  0000 swr_alloc".
        tabela = sec[1].split("\n", 1)[1].split("\n\n", 1)[0]
        names = set(re.findall(r"^\s*\[\s*\d+\]\s+(?:\+base\[\s*\d+\]\s+[0-9a-fA-F]+\s+)?(\S+)$", tabela, re.M))
        return names, deps_pe(txt)
    if tool == "llvm-nm":
        txt = subprocess.run(["llvm-nm", "-g", "--defined-only", path], capture_output=True, text=True, check=True).stdout
        names = {l.split()[-1] for l in txt.splitlines() if l.strip()}
        libs = subprocess.run(["llvm-objdump", "--macho", "--dylibs-used", path], capture_output=True, text=True).stdout
        deps = {os.path.basename(l.split()[0]) for l in libs.splitlines()[1:] if l.strip()}
        return names, deps
    txt = subprocess.run(["nm", "-D", "--defined-only", path], capture_output=True, text=True, check=True).stdout
    names = {l.split()[-1] for l in txt.splitlines() if l.strip()}
    needed = subprocess.run(["objdump", "-p", path], capture_output=True, text=True).stdout
    return names, set(re.findall(r"NEEDED\s+(\S+)", needed))


def deps_pe(txt):
    return set(re.findall(r"DLL Name: (\S+)", txt))


falta = False
for f in sorted(os.listdir(old)):
    if not re.match(r"^(lib)?(avcodec|avdevice|avfilter|avformat|avutil|swresample|swscale)", f):
        continue
    po, pn = os.path.join(old, f), os.path.join(new, f)
    if not os.path.isfile(pn):
        print(f"{f}: SEM arquivo novo")
        falta = True
        continue
    eo, do = exports(po)
    en, dn = exports(pn)
    if not eo or not en:
        print(f"{f}: a leitura das exportações veio vazia ({len(eo)} antes, {len(en)} agora): conferência inválida")
        falta = True
        continue
    missing = sorted(eo - en)
    print(f"{f}: {len(eo)} símbolos antes, {len(en)} agora, {len(missing)} faltando; depende de: {', '.join(sorted(dn))}")
    if dn - do:
        print(f"    dependências novas: {', '.join(sorted(dn - do))}")
    if missing:
        falta = True
        print("    faltando:", ", ".join(missing[:40]), "..." if len(missing) > 40 else "")
sys.exit(1 if falta else 0)
