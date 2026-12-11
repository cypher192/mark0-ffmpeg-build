#!/bin/bash
# Compila o FFmpeg do MARK0 para windows-x86_64 (rodar no shell MINGW64 do MSYS2).
# Uso: compilar-windows.sh <pasta do javacpp-presets 1.5.14>
#   A pasta é um clone de https://github.com/bytedeco/javacpp-presets na tag 1.5.14 (com core.autocrlf=false).
#   O script adapta ffmpeg/cppbuild.sh com o aplicar-mark0.py (se ainda não foi adaptado) e compila.
set -eu
AQUI="$(cd "$(dirname "$0")" && pwd)"
PRESETS="${1:?informe a pasta do javacpp-presets 1.5.14}"
cd "$PRESETS"
if ! grep -q "MARK0: dav1d, AMF e libvpl" ffmpeg/cppbuild.sh; then
    python3 "$AQUI/aplicar-mark0.py" ffmpeg/cppbuild.sh
fi
export MAKEJ=${MAKEJ:-8}
# CMake 4 recusa projetos que pedem CMake < 3.5 (x265 3.4 etc.); a bytedeco usa um CMake 3.x.
export CMAKE_POLICY_VERSION_MINIMUM=3.5
# o Python do MinGW só acha a pasta pessoal pelo USERPROFILE (o Meson precisa dela para procurar dependências pelo CMake)
export USERPROFILE="${USERPROFILE:-$(cygpath -w "$HOME")}"
# Sempre do zero: a receita reaplica os patches do FFmpeg, que falham sobre fontes já corrigidas.
rm -rf ffmpeg/cppbuild/windows-x86_64-gpl
bash cppbuild.sh -platform windows-x86_64 -extension -gpl install ffmpeg
