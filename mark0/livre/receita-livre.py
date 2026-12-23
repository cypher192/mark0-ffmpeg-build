#!/usr/bin/env python3
"""
Castelo de Cobertas, versão livre: adapta o cppbuild.sh do FFmpeg (macOS e Linux) para compilar sem os codecs proprietários
e com os decodificadores que só chamam o sistema. No Windows a compilação é a do compilar-windows.sh.

Uso: python3 receita-livre.py <presets>/ffmpeg/cppbuild.sh [--lgpl]      (altera o arquivo; falha se a receita tiver mudado)
--lgpl: sem --enable-gpl. O FFmpeg fica LGPL 3 ou posterior (--enable-version3 continua, pelo opencore-amr e vo-amrwbenc).
"""
import os
import re
import sys

p = sys.argv[1]
lgpl = "--lgpl" in sys.argv[2:]
aqui = os.path.dirname(os.path.abspath(__file__))
s = open(p, encoding="utf-8", newline="").read()

for f in ("--enable-libopenh264", "--enable-libx264", "--enable-libx265", "--enable-hwaccel=h264_vulkan", "--enable-hwaccel=hevc_vulkan"):
    assert " " + f in s, f
    s = s.replace(" " + f, "")
if lgpl:
    assert s.count(" --enable-gpl") == 1
    s = s.replace(" --enable-gpl", "")

blocos = re.split(r"(?m)^(    [a-z0-9_-]+\)\n)", s)     # um pedaço por plataforma
feitos = []
for i in range(1, len(blocos), 2):
    nome = blocos[i].strip()[:-1]
    if nome not in ("linux-x86_64", "linux-arm64", "macosx-arm64", "macosx-x86_64"):
        continue
    so = nome.split("-")[0]
    novo, n = re.subn(r"(?m)^( *)(LDEXEFLAGS=.* \./configure --prefix=\.\.) ",
                      lambda m: f'{m[1]}python3 "{aqui}/aplicar-livre.py" .\n'
                                f'{m[1]}LIVRE="$(python3 "{aqui}/aplicar-livre.py" --opcoes . {so} | tr "\\n" " ")"\n'
                                f'{m[1]}[[ "$LIVRE" == *h264* ]]\n'
                                f"{m[1]}{m[2]} $LIVRE ", blocos[i + 1])
    assert n == 1, (nome, n)
    blocos[i + 1] = novo
    feitos.append(nome)
assert len(feitos) == 4, feitos
open(p, "w", encoding="utf-8", newline="").write("".join(blocos))
print("receita livre" + (" LGPL" if lgpl else "") + " em:", ", ".join(feitos))
