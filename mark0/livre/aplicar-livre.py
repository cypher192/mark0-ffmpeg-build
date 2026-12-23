#!/usr/bin/env python3
"""
Castelo de Cobertas, versão livre: põe no código do FFmpeg 8.1.4 os decodificadores que só chamam a API do sistema
(mfdec.c no Windows, vtdec.c no macOS, gstdec.c no Linux) e escreve as opções do ./configure que tiram os codecs proprietários.

Uso: python3 aplicar-livre.py <pasta do código do FFmpeg>            aplica
     python3 aplicar-livre.py --opcoes <pasta do código do FFmpeg> [windows|macosx|linux]   imprime as opções, uma por linha
"""
import os
import re
import shutil
import subprocess
import sys

# Fora da versão livre (decisão do Gustavo, 21/12/2026): H.264, H.265, H.266, VC-1/WMV, RealVideo, ProRes, AAC, E-AC-3,
# DTS e TrueHD. Ficam: VP8, VP9, AV1, Opus, Vorbis, FLAC, MPEG-2, MPEG-4 parte 2 (Xvid), MP3 e AC-3.
# Junto com cada um saem os decodificadores que reaproveitam o mesmo código (imm5 usa o H.264 e o H.265; mss2, o VC-1) e
# os da mesma família (som do WMV e do RealMedia).
FORA = re.compile(r"^(lib)?(h264|x264|x264rgb|x262|x265|openh264|hevc|vvc|vc1|vc1image|wmv[123]|wmv3image|mss2|imm5|"
                  r"wma(v1|v2|pro|voice|lossless)|xma[12]|rv[1-6]0|cook|ra_144|ra_288|sipr|ralf|prores|aac|fdk_aac|eac3|dca|"
                  r"truehd|mlp|xevd|kvazaar|vvenc|mpeghdec)(_.*)?$")
# Decodificadores que chamam o sistema operacional. O do AAC no macOS já existe no FFmpeg (AudioToolbox).
SISTEMA = {
    "windows": {"h264_mf", "hevc_mf", "aac_mf"},
    "macosx": {"h264_vt", "hevc_vt", "aac_at"},
    "linux": {"h264_gst", "hevc_gst", "aac_gst"},
}


def lista(src, tipo):
    txt = subprocess.run(["sh", "./configure", f"--list-{tipo}s"], cwd=src, capture_output=True, text=True, check=True).stdout
    return sorted(txt.split())


if sys.argv[1] == "--opcoes":
    src = sys.argv[2]
    novos = SISTEMA[sys.argv[3] if len(sys.argv) > 3 else "windows"]
    for tipo in ("decoder", "encoder", "hwaccel"):
        for n in lista(src, tipo):
            if FORA.match(n) and not (tipo == "decoder" and n in novos):
                print(f"--disable-{tipo}={n}")
    for n in sorted(novos):
        print(f"--enable-decoder={n}")
    sys.exit(0)

src = sys.argv[1]
aqui = os.path.dirname(os.path.abspath(__file__))
for f in ("mfdec.c", "vtdec.c", "gstdec.c", "sistema_ps.h"):
    shutil.copy(os.path.join(aqui, f), os.path.join(src, "libavcodec", f))


def troca(arquivo, velho, novo):
    p = os.path.join(src, arquivo)
    s = open(p, encoding="utf-8", newline="").read()
    if novo in s:
        return
    assert s.count(velho) == 1, (arquivo, velho, s.count(velho))
    open(p, "w", encoding="utf-8", newline="").write(s.replace(velho, novo))


for n in ("aac", "h264", "hevc"):
    e = f"extern const FFCodec ff_{n}_mf_encoder;\n"
    troca("libavcodec/allcodecs.c", e, e + f"extern const FFCodec ff_{n}_mf_decoder;\n")
    U = n.upper()
    mk = re.search(rf"^OBJS-\$\(CONFIG_{U}_MF_ENCODER\).*\n", open(os.path.join(src, "libavcodec/Makefile")).read(), re.M).group(0)
    troca("libavcodec/Makefile", mk, mk + f"OBJS-$(CONFIG_{U}_MF_DECODER)         += mfdec.o mf_utils.o\n")
    d = f'\n{n}_mf_encoder_deps="mediafoundation"\n'
    # O mfdec.c lê SPS de H.264 e de H.265 no mesmo arquivo, então precisa dos dois leitores mesmo quando só há AAC.
    sel = "aac_parser h264_parser hevc_parser" if n == "aac" else f"{n}_mp4toannexb_bsf h264_parser hevc_parser"
    troca("configure", d, d + f'{n}_mf_decoder_deps="mediafoundation"\n{n}_mf_decoder_select="{sel}"\n')

# macOS e Linux: depois do último decodificador de cada formato na lista, com as dependências de cada um.
for sufixo, arquivo, deps, formatos in (("vt", "vtdec", "videotoolbox", ("h264", "hevc")), ("gst", "gstdec", "libdl pthreads", ("h264", "hevc", "aac"))):
    for n in formatos:
        e = f"extern const FFCodec ff_{n}_mf_decoder;\n"
        troca("libavcodec/allcodecs.c", e, e + f"extern const FFCodec ff_{n}_{sufixo}_decoder;\n")
        U = n.upper()
        mk = f"OBJS-$(CONFIG_{U}_MF_DECODER)         += mfdec.o mf_utils.o\n"
        troca("libavcodec/Makefile", mk, mk + f"OBJS-$(CONFIG_{U}_{sufixo.upper()}_DECODER)         += {arquivo}.o\n")
        # O gstdec.c lê SPS de H.264 e de H.265 no mesmo arquivo, então precisa dos dois leitores mesmo quando só há AAC.
        sel = f"{n}_mp4toannexb_bsf h264_parser hevc_parser" if n != "aac" else "aac_parser h264_parser hevc_parser"
        d = f'{n}_mf_decoder_deps="mediafoundation"\n'
        troca("configure", d, f'{n}_{sufixo}_decoder_deps="{deps}"\n{n}_{sufixo}_decoder_select="{sel}"\n' + d)
print("aplicado em", src)
