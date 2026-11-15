import io.github.lasimeri.phioffload.trace.Recorder;
import java.nio.file.Files;
import java.nio.file.Path;

/** The mod's recorder on a given Java runtime, outside the game: start, spin, dump, report. */
public final class RecGate {
    public static void main(String[] args) throws Exception {
        Recorder.start();
        long end = System.nanoTime() + 500_000_000L;
        double sink = 0;
        while (System.nanoTime() < end) {
            sink += Math.sqrt(sink + 1.0);
        }
        Path file = Path.of(args[0]);
        String line = Recorder.dump(file);
        System.out.println(System.getProperty("java.vm.vendor") + " " + System.getProperty("java.version") + ": " + Recorder.state() + "; " + line + "; bytes " + Files.size(file) + "; spun to " + (long) sink);
    }
}
