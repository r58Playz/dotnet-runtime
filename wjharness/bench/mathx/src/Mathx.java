// Edge-value check for the Java methods the IKVM fork's IKVM_MATH_INTRINSICS sends to the CLR (intrinsics.cs, JVM.cs):
// Math / StrictMath floor and ceil (bit 1), Integer / Long numberOfTrailingZeros, numberOfLeadingZeros and bitCount
// (bit 2). Every batch hashes the results of all eight over the same inputs: fixed edge values (NaN, +-0.0, +-inf, the
// halves, 2^52 +- 0.5, MIN_VALUE / MAX_VALUE, 0, -1, the powers of two) and pseudo-random ones (an LCG: raw bit patterns,
// NaNs included, and values of every magnitude). The checksum is the hash, so it must equal HotSpot's (`java -jar
// mathx.jar`); a batch whose hash differs from the first batch's is printed, and the run's checksum becomes 0. Doubles
// are hashed with doubleToLongBits (NaN canonical: Java does not fix a NaN's payload, -0.0 still differs from 0.0).
// Prints [bench] lines in IkvmBenchmarkStarter's format (wj j2d/run --jar mathx.jar drives it). Args (or -Dmathx.n /
// -Dmathx.batches): random inputs a batch, batches.
public class Mathx {
    static final double[] DE = {
        Double.NaN, 0.0, -0.0, Double.POSITIVE_INFINITY, Double.NEGATIVE_INFINITY, 0.5, -0.5, 1.5, -1.5, 2.5, -2.5,
        0.49999999999999994, -0.49999999999999994, 1.0, -1.0, 4503599627370496.0, -4503599627370496.0,
        4503599627370495.5, -4503599627370495.5, 9007199254740993.0, Double.MIN_VALUE, -Double.MIN_VALUE,
        Double.MAX_VALUE, -Double.MAX_VALUE, Double.MIN_NORMAL, -Double.MIN_NORMAL, 1e-300, -1e-300, 1e300, -1e300,
        2147483647.5, -2147483648.5, 0.1, -0.1, 0.9999999999999999, -0.9999999999999999, Double.longBitsToDouble(0x7ff8000000000001L),
        Double.longBitsToDouble(0xfff0000000000001L)
    };
    static final int[] IE = { 0, 1, -1, 2, -2, 3, Integer.MIN_VALUE, Integer.MAX_VALUE, Integer.MIN_VALUE + 1, 0x80000001, 0x7ffffffe,
        0x00010000, 0x0000ffff, 0xffff0000, 0x55555555, 0xaaaaaaaa, 0x00000100, 0x40000000 };
    static final long[] LE = { 0L, 1L, -1L, 2L, Long.MIN_VALUE, Long.MAX_VALUE, Long.MIN_VALUE + 1, 0x8000000000000001L,
        0x0000000100000000L, 0x00000000ffffffffL, 0xffffffff00000000L, 0x5555555555555555L, 0xaaaaaaaaaaaaaaaaL,
        0x0000000080000000L, 0x4000000000000000L };

    static long mix(long h, long v) { h ^= v; h *= 0x9E3779B97F4A7C15L; return h ^ (h >>> 29); }

    static long hd(long h, double d) {
        h = mix(h, Double.doubleToLongBits(Math.floor(d)));
        h = mix(h, Double.doubleToLongBits(Math.ceil(d)));
        h = mix(h, Double.doubleToLongBits(StrictMath.floor(d)));
        h = mix(h, Double.doubleToLongBits(StrictMath.ceil(d)));
        return h;
    }
    static long hi(long h, int i) {
        h = mix(h, Integer.numberOfTrailingZeros(i));
        h = mix(h, Integer.numberOfLeadingZeros(i));
        return mix(h, Integer.bitCount(i));
    }
    static long hl(long h, long l) {
        h = mix(h, Long.numberOfTrailingZeros(l));
        h = mix(h, Long.numberOfLeadingZeros(l));
        return mix(h, Long.bitCount(l));
    }

    static long batch(int n) {
        long h = 1;
        for (double d : DE) h = hd(h, d);
        for (int i : IE) h = hi(h, i);
        for (long l : LE) h = hl(h, l);
        for (int k = 0; k < 64; k++) { h = hi(h, 1 << k); h = hl(h, 1L << k); h = hi(h, -(1 << k)); h = hl(h, -(1L << k)); }
        long s = 0x2545F4914F6CDD1DL;
        for (int k = 0; k < n; k++) {
            s = s * 6364136223846793005L + 1442695040888963407L;
            long r = s ^ (s >>> 31);
            h = hd(h, Double.longBitsToDouble(r));                              // any bit pattern, NaNs and subnormals too
            h = hd(h, (double) (r >> 11) * 0x1p-53 * Math.scalb(1.0, (int) (r & 127) - 64));   // every magnitude near integers
            h = hd(h, (double) (r % 2000001) / 2.0);                            // halves
            h = hi(h, (int) r); h = hi(h, (int) (r >>> 40));
            h = hl(h, r); h = hl(h, r >>> (r & 63));
        }
        return h;
    }

    static int arg(String[] a, int i, String p, int d) {
        if (a.length > i) return Integer.parseInt(a[i]);
        return Integer.getInteger(p, d);
    }

    public static void main(String[] args) {
        int n = arg(args, 0, "mathx.n", 200000), batches = arg(args, 1, "mathx.batches", 20);
        System.out.println("[bench] fixed-work: mathx, " + batches + " batches of " + n + " random inputs");
        long t0 = System.nanoTime();
        long first = batch(n);
        System.out.println("[bench] warmup " + n + " steps in " + ((System.nanoTime() - t0) / 1e6) + " ms ("
            + ((System.nanoTime() - t0) / 1e6 / n) + " ms/step)");
        int bad = 0;
        for (int i = 1; i <= batches; i++) {
            long t = System.nanoTime(), h = batch(n);
            double ms = (System.nanoTime() - t) / 1e6;
            if (h != first) { bad++; System.out.println("[mathx] batch " + i + " hash " + Long.toHexString(h) + " != first " + Long.toHexString(first)); }
            System.out.println("[bench] batch " + i + "/" + batches + ": " + ms + " ms (" + (ms / n) + " ms/step)");
        }
        System.out.println("[mathx] hash " + Long.toHexString(first) + ", batches differing from the first: " + bad);
        System.out.println("[bench] mean 0 ms/step over 0 steps; best batch 0 ms/step");
        System.out.println("[bench] checksum " + (bad == 0 ? first : 0));
    }
}
