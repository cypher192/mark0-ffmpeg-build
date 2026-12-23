import org.bytedeco.ffmpeg.avcodec.AVCodec;
import org.bytedeco.ffmpeg.global.*;
import org.bytedeco.javacpp.Loader;
import org.bytedeco.javacv.*;
import java.io.File;
import java.util.*;

/** Abre o FFmpeg da versão livre pelo JAR, como o app faz, e decodifica as amostras pelo JavaCV. */
public class ConfereJar {
    public static void main(String[] a) throws Exception {
        for (Class<?> c : new Class<?>[]{avutil.class, swresample.class, avcodec.class, avformat.class, swscale.class, avfilter.class, avdevice.class}) Loader.load(c);
        System.out.println("FFmpeg " + avutil.av_version_info().getString() + " em " + Loader.getPlatform() + ", " + System.getProperty("java.version"));
        int ruins = 0;
        String licenca = avcodec.avcodec_license().getString();
        System.out.println("licença: " + licenca);
        if ("lgpl".equals(System.getProperty("mark0.licenca")) && !licenca.startsWith("LGPL")) { System.out.println("FALHA: não é LGPL"); ruins++; }
        for (String n : new String[]{"h264", "hevc", "aac", "eac3", "dca", "prores"}) {
            AVCodec c = avcodec.avcodec_find_decoder_by_name(n);
            if (c != null && !c.isNull()) { System.out.println("FALHA: veio o decodificador proprietário " + n); ruins++; }
        }
        for (int id : new int[]{avcodec.AV_CODEC_ID_H264, avcodec.AV_CODEC_ID_HEVC, avcodec.AV_CODEC_ID_AAC, avcodec.AV_CODEC_ID_AV1, avcodec.AV_CODEC_ID_VP9, avcodec.AV_CODEC_ID_VP8}) {
            AVCodec c = avcodec.avcodec_find_decoder(id);
            System.out.println(avcodec.avcodec_get_name(id).getString() + " -> " + (c == null ? "nenhum" : c.name().getString()));
            if (c == null) ruins++;
        }
        for (String n : new String[]{"libvpx", "libvpx-vp9", "libsvtav1", "libaom-av1", "libopus"})
            if (avcodec.avcodec_find_encoder_by_name(n) == null) { System.out.println("FALHA: falta o codificador " + n); ruins++; }
        File[] fs = new File(a[0]).listFiles((d, n) -> n.matches(".*\\.(mp4|mkv|ts|avi|aac)"));
        Arrays.sort(fs);
        for (File f : fs) {
            if (f.getName().startsWith("h264-10")) continue;
            int v = 0; long s = 0;
            FFmpegFrameGrabber g = new FFmpegFrameGrabber(f);
            g.start();
            for (Frame fr; (fr = g.grab()) != null; ) { if (fr.image != null) v++; if (fr.samples != null) s += fr.samples[0].limit() / g.getAudioChannels(); }
            boolean ok = (g.getVideoCodec() == 0 || v == 60) && (g.getAudioCodec() == 0 || s > 90000);
            g.stop(); g.release();
            System.out.println((ok ? "OK    " : "FALHA ") + f.getName() + ": " + v + " quadros, " + s + " amostras");
            if (!ok) ruins++;
        }
        String exe = Loader.load(org.bytedeco.ffmpeg.ffmpeg.class);
        Process p = new ProcessBuilder(exe, "-hide_banner", "-v", "error", "-i", new File(a[0], "h264.mp4").getPath(), "-f", "null", "-").inheritIO().start();
        int r = p.waitFor(); System.out.println("programa ffmpeg do JAR: saída " + r); if (r != 0) ruins++;
        System.out.println("RUINS: " + ruins);
        System.exit(ruins == 0 ? 0 : 1);
    }
}
