import org.bytedeco.ffmpeg.global.*;
import org.bytedeco.javacpp.Loader;
import org.bytedeco.javacv.*;
import java.io.File;

/** Abre o FFmpeg do MARK0 pelo JAR, como o app faz, codifica e decodifica um vídeo curto pelo programa e pelo JavaCV. */
public class ConfereJar {
    public static void main(String[] a) throws Exception {
        for (Class<?> c : new Class<?>[]{avutil.class, swresample.class, avcodec.class, avformat.class, swscale.class, avfilter.class, avdevice.class}) Loader.load(c);
        System.out.println("FFmpeg " + avutil.av_version_info().getString() + " em " + Loader.getPlatform() + ", Java " + System.getProperty("java.version"));
        int ruins = 0;
        for (String n : new String[]{"libdav1d", "h264", "hevc", "vp9", "aac", "opus"})
            if (avcodec.avcodec_find_decoder_by_name(n) == null) { System.out.println("FALHA: falta o decodificador " + n); ruins++; }
        for (String n : new String[]{"libsvtav1", "libvpx-vp9", "libx264", "libopus"})
            if (avcodec.avcodec_find_encoder_by_name(n) == null) { System.out.println("FALHA: falta o codificador " + n); ruins++; }
        String exe = Loader.load(org.bytedeco.ffmpeg.ffmpeg.class);
        File av1 = new File("teste-av1.mkv");
        int r = new ProcessBuilder(exe, "-hide_banner", "-v", "error", "-y", "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=30",
                "-frames:v", "60", "-c:v", "libsvtav1", av1.getPath()).inheritIO().start().waitFor();
        System.out.println("programa ffmpeg do JAR (SVT-AV1): saída " + r); if (r != 0) ruins++;
        FFmpegFrameGrabber g = new FFmpegFrameGrabber(av1);
        g.setVideoCodecName("libdav1d");
        g.start(); int v = 0;
        for (Frame fr; (fr = g.grabImage()) != null; ) v++;
        System.out.println("JavaCV com " + g.getVideoCodecName() + ": " + v + " quadros"); if (v != 60) ruins++;
        g.stop(); g.release();
        System.out.println("RUINS: " + ruins);
        System.exit(ruins == 0 ? 0 : 1);
    }
}
