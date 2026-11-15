import io.github.lasimeri.phioffload.card.NativeLib;
import io.github.lasimeri.phioffload.card.PolyGate;
import io.github.lasimeri.phioffload.card.Pvc;

/** The jar alone, no library path given: NativeLib must unpack libpvc.so and the pool must answer. */
public final class JarGate {
    public static void main(String[] args) {
        String lib = NativeLib.path();
        System.out.println("library: " + (lib == null ? NativeLib.why() : lib));
        if (lib == null) {
            System.exit(1);
        }
        boolean pass = true;
        try (Pvc card = Pvc.open(lib, "/dev/shm/phi-hostmem")) {
            for (int r = 1; r <= 3; r++) {
                PolyGate.Result res = PolyGate.run(card, 1048576, 120);
                System.out.println("round " + r + ": " + res.line());
                pass &= res.pass();
            }
        }
        System.out.println(pass ? "PASS" : "FAIL");
        System.exit(pass ? 0 : 1);
    }
}
