# FFmpeg do MARK 0

Branch `mark0-ffmpeg`: a tag 1.5.14 do javacpp-presets (FFmpeg 8.1.2) com o `ffmpeg/cppbuild.sh` adaptado pelo
`mark0/aplicar-mark0.py` para incluir:

- dav1d 1.5.5 (BSD-2): decodificador AV1 em software com várias threads, em todas as plataformas;
- libvpl 2.17.0 (MIT): no lugar do libmfx, para o QSV da Intel (inclusive Arc, Xe e Core Ultra), Windows e Linux x86_64;
- cabeçalhos do AMF 1.5.3 (MIT): codificadores da AMD (h264_amf, hevc_amf, av1_amf), Windows e Linux x86_64.

Só a variante `-gpl` é usada. O workflow `.github/workflows/ffmpeg-mark0.yml` compila linux-x86_64, linux-arm64,
macosx-x86_64, macosx-arm64 e windows-x86_64 com as próprias ações da bytedeco e guarda os JARs como artefatos.

Estas são as fontes correspondentes aos binários do FFmpeg distribuídos com o MARK 0 (GPL v3).
