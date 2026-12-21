#!/usr/bin/env python3
"""
Confere os decodificadores do sistema da versão livre contra as amostras de amostras/ (sintéticas, com a referência feita
pelo decodificador do FFmpeg completo). Imagem: quadro a quadro, idêntica, com os mesmos tempos. Som: mesma duração e
erro pequeno. Uso: python3 conferir.py <ffmpeg> <pasta das amostras> [nome que pode falhar ...]
"""
import array, os, subprocess, sys

sys.stdout.reconfigure(encoding="utf-8")

ff, pasta, podem = sys.argv[1], sys.argv[2], set(sys.argv[3:])
ruins = []


def roda(*a, **k):
    try:
        return subprocess.run([ff, "-nostdin", "-hide_banner", "-v", "warning", *a], capture_output=True, timeout=90, **k)
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(a, 124, b"", b"PAROU: 90 s sem terminar")


def linhas(t):
    return [tuple(x.strip() for x in l.split(",")) for l in t.splitlines() if l and l[0] != "#"]


def diz(nome, ok, txt, err=b""):
    print(("OK    " if ok else "FALHA ") + nome + ": " + txt)
    if err and not ok:
        print("      " + err.decode("utf-8", "replace").strip().replace("\n", "\n      ")[:1500])
    if not ok and nome.split(" ")[0] not in podem:
        ruins.append(nome)


for f in sorted(os.listdir(pasta)):
    p = os.path.join(pasta, f)
    for ref, extra in ((p + ".ref", []), (p + ".salto.ref", ["-ss", "1.3"])):
        if f.endswith((".ref", ".pcm")) or not os.path.isfile(ref):
            continue
        fmt = "yuv420p10le" if f.startswith(("hevc10", "h264-10")) else "yuvj420p" if f.startswith("faixa") else "yuv420p"
        r = roda(*extra, "-i", p, "-map", "0:v", "-fps_mode", "passthrough", "-pix_fmt", fmt, "-f", "framemd5", "-")
        a, b = linhas(open(ref).read()), linhas(r.stdout.decode())
        img = sum(x[5] == y[5] for x, y in zip(a, b))
        # AVI não guarda tempo de exibição: vale o ritmo certo, com o começo onde o decodificador puser.
        d = int(b[0][2]) - int(a[0][2]) if a and b and f.endswith(".avi") else 0
        tempo = sum(int(x[2]) + d == int(y[2]) for x, y in zip(a, b))
        diz(f + (" (salto)" if extra else ""), len(a) == len(b) == img == tempo,
            f"{len(b)} de {len(a)} quadros, {img} idênticos, {tempo} no tempo certo" + (f" (começo {d:+d})" if d else ""), r.stderr)
    if os.path.isfile(p + ".pcm"):
        r = roda("-i", p, "-map", "0:a", "-af", "aresample=async=1:first_pts=0", "-c:a", "pcm_s16le", "-f", "s16le", "-")
        a, b = array.array("h"), array.array("h")
        a.frombytes(open(p + ".pcm", "rb").read())
        b.frombytes(r.stdout[: len(r.stdout) // 2 * 2])
        n, canais = min(len(a), len(b)), 6 if "51" in f else 1
        # desvio de até 2 blocos de AAC no começo é aceito, mas dito
        melhor = None
        for d in range(-2112, 2113, 1) if n else ():
            passo = canais * 997
            s = [(i, i + d * canais) for i in range(canais * 4096, n - canais * 4096, passo)]
            e = sum(abs(a[i] - b[j]) for i, j in s) / max(len(s), 1)
            if melhor is None or (e, abs(d)) < (melhor[0], abs(melhor[1])):
                melhor = (e, d)
        ok = bool(melhor) and abs(len(a) - len(b)) <= 2112 * canais and melhor[0] < 40 and melhor[1] == 0
        diz(f + " (som)", ok, f"{len(b) // canais} de {len(a) // canais} amostras, erro médio e desvio {melhor}", r.stderr)
print("RUINS:", ", ".join(ruins) if ruins else "nenhum")
sys.exit(1 if ruins else 0)
