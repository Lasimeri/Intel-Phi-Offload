package io.github.lasimeri.phioffload.card;

import static java.lang.foreign.ValueLayout.JAVA_FLOAT;
import static java.lang.foreign.ValueLayout.JAVA_INT;

import java.lang.foreign.MemorySegment;

/**
 * The bridge's gate: the worker's K_POLY30 (a degree-30 Horner polynomial, float32) run over the
 * pool from Java, every output bit checked against Math.fma. Runs standalone and from the mod.
 */
public final class PolyGate {
    private static final int DEG = 30;
    private static final int LANES = 16;

    private PolyGate() {}

    /** One round's verdict, as a line a log or a chat message can carry. */
    public record Result(boolean pass, String line) {}

    public static Result run(Pvc card, long elements, int threads) {
        long n = elements - elements % Pvc.CHUNK;
        long coefLen = (long) (DEG + 1) * LANES * 4;
        long inOff = Pvc.OFF_DATA;
        long coefOff = Pvc.roundUp(inOff + n * 4);
        long outOff = Pvc.roundUp(coefOff + coefLen);
        MemorySegment w = card.window();
        if (n <= 0 || Pvc.roundUp(outOff + n * 4) + Pvc.BLOCK > w.byteSize()) {
            return new Result(false, "n " + n + " does not fit the window of " + w.byteSize() + " bytes");
        }
        float[] cv = new float[DEG + 1];
        for (int k = 0; k <= DEG; k++) {
            cv[k] = 1.0f + k * 0.01f;
            for (int l = 0; l < LANES; l++) {
                w.set(JAVA_FLOAT, coefOff + 4L * (k * LANES + l), cv[k]);
            }
        }
        int[] want = new int[(int) n];
        for (int i = 0; i < n; i++) {
            float x = 0.5f + (i % 64) * 0.001f;
            float acc = cv[0];
            for (int k = 1; k <= DEG; k++) {
                acc = Math.fma(x, acc, cv[k]);
            }
            w.set(JAVA_FLOAT, inOff + 4L * i, x);
            want[i] = Float.floatToRawIntBits(acc);
        }
        w.asSlice(outOff, n * 4).fill((byte) 0xa5);
        long t0 = System.nanoTime();
        Pvc.Reply rep = card.call(Pvc.K_POLY30, threads, n, inOff, outOff, coefOff, coefLen, 60.0);
        double wallMs = (System.nanoTime() - t0) / 1e6;
        long bad = 0;
        long control = 0;
        int flipped = (int) (n / 2);
        for (int i = 0; i < n; i++) {
            int got = w.get(JAVA_INT, outOff + 4L * i);
            bad += got != want[i] ? 1 : 0;
            control += got != (i == flipped ? want[i] ^ 1 : want[i]) ? 1 : 0;
        }
        boolean pass = rep.status() == 0 && bad == 0 && control == 1;
        return new Result(pass, String.format(
            "n %d, slices %d, status %d, wrong %d, control %d (want %d); ms compute %.3f pull %.3f push %.3f total %.3f wall %.3f",
            n, rep.slices(), rep.status(), bad, control, bad + 1, rep.computeNs() / 1e6, rep.pullNs() / 1e6,
            rep.pushNs() / 1e6, rep.totalNs() / 1e6, wallMs));
    }

    /** PolyGate LIBRARY [N [THREADS [ROUNDS]]] */
    public static void main(String[] args) {
        if (args.length < 1) {
            System.err.println("usage: PolyGate /path/to/libpvc.so [N [THREADS [ROUNDS]]]");
            System.exit(2);
        }
        long n = args.length > 1 ? Long.parseLong(args[1]) : 1048576;
        int threads = args.length > 2 ? Integer.parseInt(args[2]) : 120;
        int rounds = args.length > 3 ? Integer.parseInt(args[3]) : 3;
        boolean pass = true;
        try (Pvc card = Pvc.open(args[0], "/dev/shm/phi-hostmem")) {
            for (int r = 1; r <= rounds; r++) {
                Result res = run(card, n, threads);
                System.out.println("round " + r + ": " + res.line());
                pass &= res.pass();
            }
        }
        System.out.println(pass ? "PASS" : "FAIL");
        System.exit(pass ? 0 : 1);
    }
}
