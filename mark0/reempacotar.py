#!/usr/bin/env python3
"""
MARK0: monta o JAR de uma plataforma trocando, no JAR da bytedeco, as bibliotecas do FFmpeg pelas da compilação própria.

As JNI da bytedeco (jniavcodec etc.) continuam as mesmas: a versão do FFmpeg é a mesma (8.1.2) e só mudaram as
bibliotecas externas embutidas, então a interface pública não muda. Quem confere isso é o compara-exportacoes.py.

Uso: python3 reempacotar.py <jar da bytedeco> <pasta com as bibliotecas novas> <jar de saída> <marca> [arquivo extra ...]
  A pasta tem os arquivos com os mesmos nomes do JAR (avcodec-62.dll, libavcodec.so.62, ...). Só entram os que já
  existem no JAR; um nome do JAR sem arquivo novo correspondente fica como está, e isso vai para a saída.
  Arquivos extras (caminho=nome) entram na pasta da plataforma no JAR, trocando um de mesmo nome se já houver (por
  exemplo, a libwinpthread-1.dll do MSYS2).
  A marca vai em org/bytedeco/ffmpeg/<plataforma>-gpl/mark0-ffmpeg-build.txt (o FfmpegLoad lê a da plataforma em uso).
  Se faltar alguma biblioteca nova, nada é gravado (código 2).
"""
import os
import re
import sys
import zipfile

src, newdir, out, mark = sys.argv[1:5]
extras = dict(a.split("=", 1) for a in sys.argv[5:])

nomes_ffmpeg = ("avcodec", "avdevice", "avfilter", "avformat", "avutil", "swresample", "swscale", "ffmpeg", "ffprobe")

def eh_ffmpeg(base: str) -> bool:
    b = base[3:] if base.startswith("lib") else base
    return any(b == n or b.startswith(n + "-") or b.startswith(n + ".") for n in nomes_ffmpeg) and not base.startswith("libjni")

def nome_proprio(data: bytes) -> bytes:
    """
    Versão livre no Linux: dá às bibliotecas do FFmpeg um nome interno próprio (libavcodec.so.62 → libcccodec.so.62). O
    GStreamer do sistema decodifica com o FFmpeg do sistema, no mesmo processo; se os dois tivessem o mesmo nome interno, o
    carregador do Linux daria a ele o nosso, que não tem H.264. Os arquivos continuam com o mesmo nome. Mesmo tamanho, então
    basta trocar o texto; vale para as bibliotecas e para as JNI que dependem delas.
    """
    data = re.sub(rb"(?<![\w/.-])libav(codec|device|filter|format|util)(\.so\.\d+)(?=\0)", rb"libcc\1\2", data)
    return re.sub(rb"(?<![\w/.-])libsw(resample|scale)(\.so\.\d+)(?=\0)", rb"libcs\1\2", data)

trocados, mantidos = [], []
renomeados = 0
pasta_plataforma = None
usados = set()
with zipfile.ZipFile(src) as zin, zipfile.ZipFile(out + ".tmp", "w", zipfile.ZIP_DEFLATED, compresslevel=9) as zout:
    for info in zin.infolist():
        base = info.filename.rsplit("/", 1)[-1]
        if base == "mark0-ffmpeg-build.txt" or info.filename == "META-INF/mark0-ffmpeg-build.txt":
            continue  # marca de um reempacotamento anterior: a nova vai no fim
        data = zin.read(info)
        if info.filename.startswith("org/bytedeco/ffmpeg/") and info.filename.count("/") == 4 and pasta_plataforma is None:
            pasta_plataforma = info.filename.rsplit("/", 1)[0]
        if info.filename.startswith("org/bytedeco/ffmpeg/") and base and eh_ffmpeg(base):
            novo = os.path.join(newdir, base)
            if os.path.isfile(novo):
                data = open(novo, "rb").read()
                trocados.append(base)
            else:
                mantidos.append(base)
        elif base in extras.values():
            for caminho, nome in extras.items():
                if nome == base:
                    data = open(caminho, "rb").read()
                    trocados.append(base)
                    usados.add(caminho)
        if "livre" in mark and data[:4] == b"\x7fELF" and base not in ("ffmpeg", "ffprobe"):
            novo_nome = nome_proprio(data)
            renomeados += novo_nome != data
            data = novo_nome
        zi = zipfile.ZipInfo(info.filename, date_time=info.date_time)
        zi.external_attr = info.external_attr
        zi.compress_type = zipfile.ZIP_DEFLATED
        zout.writestr(zi, data)
    if pasta_plataforma is None:
        sys.exit("reempacotar: o JAR não tem a pasta org/bytedeco/ffmpeg/<plataforma>")
    for caminho, nome in extras.items():
        if caminho not in usados:
            zout.writestr(f"{pasta_plataforma}/{nome}", open(caminho, "rb").read())
            trocados.append(nome + " (novo)")
    zout.writestr(f"{pasta_plataforma}/mark0-ffmpeg-build.txt", mark + "\n")
if renomeados:
    print("com nome interno próprio:", renomeados, "arquivos")
print("trocados:", ", ".join(trocados))
if mantidos:
    os.remove(out + ".tmp")
    print("ERRO, sem arquivo novo para:", ", ".join(mantidos), "· nada gravado")
    sys.exit(2)
os.replace(out + ".tmp", out)
