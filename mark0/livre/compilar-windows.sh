#!/bin/bash
# Versão livre: compila só o FFmpeg 8.1.4 (windows-x86_64) sem os codecs proprietários, com os decodificadores que chamam
# o Media Foundation (mfdec.c), sobre as bibliotecas externas já compiladas pela receita comum.
# Rodar no MINGW64. Uso: compilar-windows.sh <pasta da receita (com win-814, src814 e presets)> <pasta de saída, nova>
# Com LGPL=1, sem --enable-gpl: o FFmpeg fica LGPL 3 ou posterior.
set -e
B=$(cd "$1" && pwd); N=$2; AQUI=$(cd "$(dirname "$0")" && pwd)
OLD=$B/win-814; P=$B/presets/ffmpeg
export USERPROFILE="${USERPROFILE:-$(cygpath -w "$HOME")}"
mkdir "$N"; N=$(cd "$N" && pwd)
cp -r $OLD/include $OLD/lib $OLD/share "$N"/; mkdir "$N/bin"
cd "$N"
rm -rf include/lib{avcodec,avdevice,avfilter,avformat,avutil,swresample,swscale} lib/lib{avcodec,avdevice,avfilter,avformat,avutil,swresample,swscale}.dll.a lib/{av,sw}*.def lib/pkgconfig/lib{av,sw}*.pc
tar -xjf $B/src814/ffmpeg-8.1.4.tar.bz2
for p in ffmpeg.patch ffmpeg-vulkan.patch ffmpeg-v4l2-request-20847-ffmpeg-8.1.patch; do patch -Np1 -d ffmpeg-8.1.4 < <(tr -d '\r' < $P/$p); done
sed -i '/ANativeWindow_release/d' ffmpeg-8.1.4/libavutil/hwcontext_mediacodec.c
python3 "$AQUI/aplicar-livre.py" ffmpeg-8.1.4
mapfile -t FORA < <(python3 "$AQUI/aplicar-livre.py" --opcoes ffmpeg-8.1.4 | tr -d '\r')
[ ${#FORA[@]} -gt 60 ] || { echo "lista de codecs a tirar veio curta (${#FORA[@]})"; exit 1; }
# System32 no fim: o windres abre o gcc pelo cmd.exe.
export PATH=$N/bin:$PATH:/c/Windows/System32 PKG_CONFIG_PATH=$N/lib/pkgconfig/
cd ffmpeg-8.1.4
eval "CFG=($(sed -n 's/^#define FFMPEG_CONFIGURATION "\(.*\)"$/\1/p' $OLD/ffmpeg-8.1.4/config.h))"
LIVRE=()
for o in "${CFG[@]}"; do case "$o" in
  --enable-libx264|--enable-libx265|--enable-libopenh264|--enable-hwaccel=h264_vulkan|--enable-hwaccel=hevc_vulkan) ;;
  --enable-gpl) [ "${LGPL:-}" = 1 ] || LIVRE+=("$o");;
  *) LIVRE+=("$o");; esac; done
./configure "${LIVRE[@]}" --enable-mediafoundation "${FORA[@]}" || { tail -40 ffbuild/config.log; exit 1; }
make -j ${JOBS:-6}; make install
if [ "${LGPL:-}" = 1 ]; then ../bin/ffmpeg.exe -hide_banner -L | grep -q "Lesser General Public License" || { echo "não saiu LGPL"; exit 1; }; fi
echo BUILD_OK
