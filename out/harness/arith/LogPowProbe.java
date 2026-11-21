/**
 * What the game's LogSampler and PowFunction samplers compute is (float) Math.log((double) x) and
 * (float) Math.pow((double) x, (double) y). Math.log and Math.pow are JVM intrinsics: this JVM may
 * answer with its own routine, not fdlibm's. This probe measures, on this machine, how often the JVM's
 * answer differs from StrictMath's (fdlibm), as doubles and after the float rounding, over every
 * positive finite float for log and over a seeded sample of float pairs for pow. It decides nothing
 * about the card; it measures how reproducible the target is.
 * Args: powSamples (default 200000000).
 */
public final class LogPowProbe {
    public static void main(String[] args) {
        long samples = args.length > 0 ? Long.parseLong(args[0]) : 200_000_000L;
        long n = 0, dd = 0, df = 0;
        for (int b = 1; b < 0x7F800000; b++) {
            double x = Float.intBitsToFloat(b);
            double a = Math.log(x), s = StrictMath.log(x);
            n++;
            if (Double.doubleToRawLongBits(a) != Double.doubleToRawLongBits(s)) dd++;
            if (Float.floatToRawIntBits((float) a) != Float.floatToRawIntBits((float) s)) df++;
        }
        System.out.println("log: positive finite floats " + n + ", Math.log vs StrictMath.log: double results different " + dd + ", float results different " + df);
        long seed = 0x9E3779B97F4A7C15L, pn = 0, pdd = 0, pdf = 0;
        for (long i = 0; i < samples; i++) {
            seed ^= seed << 13; seed ^= seed >>> 7; seed ^= seed << 17;
            float x, y;
            int k = (int) ((seed >>> 40) & 3);
            if (k == 0) { x = Float.intBitsToFloat((int) seed); y = Float.intBitsToFloat((int) (seed >>> 32)); }
            else if (k == 1) { x = Float.intBitsToFloat(0x3F800000 + (int) ((seed >>> 20) & 0x3FFFFFF) - 0x1FFFFFF); y = (float) (((seed >>> 44) & 0xFFFF) - 0x8000) / 256f; }
            else if (k == 2) { x = Float.intBitsToFloat((int) ((seed & 0x7FFFFFFF) % 0x7F800000)); y = (float) (((seed >>> 33) & 0xFF) - 128) / 16f; }
            else { x = (float) (((seed >>> 13) & 0xFFFFF) - 0x80000) / 1024f; y = (float) (((seed >>> 40) & 0x3F) - 32) / 4f; }
            double a = Math.pow(x, y), s = StrictMath.pow(x, y);
            pn++;
            if (Double.doubleToRawLongBits(a) != Double.doubleToRawLongBits(s) && !(Double.isNaN(a) && Double.isNaN(s))) pdd++;
            float fa = (float) a, fs = (float) s;
            if (Float.floatToRawIntBits(fa) != Float.floatToRawIntBits(fs) && !(Float.isNaN(fa) && Float.isNaN(fs))) pdf++;
        }
        System.out.println("pow: sampled pairs " + pn + ", Math.pow vs StrictMath.pow: double results different " + pdd + ", float results different " + pdf);
    }
}
