// Correctness bench for the wasm JIT's array-fill versioning (MONO_WASM_JIT_FILL, mini-wasm-ir.inc wj_fill_run): every
// shape the guard must take (lengths at and around the byte threshold, every element width, values that are and are not
// one byte repeated, java.util.Arrays.fill's range form) and every way it must hand the loop back (a range past the end,
// a negative start, a null array), each checked against the result Java defines. The loops run often enough for every
// tier and OSR to reach them. The checksum folds every array and every exception caught; HotSpot's is the reference
// (`java -jar filltest.jar` prints it), and `[filltest] mismatches 0` must hold on every arm.
// Prints [bench] lines in IkvmBenchmarkStarter's format (wj j2d/run --jar filltest.jar drives it).
// Args (or -Dfill.rounds / -Dfill.batches): rounds per batch, batches.
import java.util.Arrays;

public class FillTest {
    static long mismatches;
    static long sum;

    static void check(boolean ok, String what) {
        if (!ok) {
            if (mismatches < 20) System.out.println("[filltest] MISMATCH " + what);
            mismatches++;
        }
    }

    static long fold(long h, long v) { return h * 31 + v; }

    // the loop shape itself, outside Arrays.fill (javac: test at the top, i++)
    static void loopFillBytes(byte[] a, int s, int n, byte v) {
        for (int i = s; i < n; i++)
            a[i] = v;
    }

    static void loopFillInts(int[] a, int s, int n, int v) {
        for (int i = s; i < n; i++)
            a[i] = v;
    }

    static void loopFillChars(char[] a, int s, int n, char v) {
        for (int i = s; i < n; i++)
            a[i] = v;
    }

    static void loopFillShorts(short[] a, int s, int n, short v) {
        for (int i = s; i < n; i++)
            a[i] = v;
    }

    static final int[] SIZES = { 0, 1, 3, 15, 16, 17, 31, 32, 33, 63, 64, 65, 100, 1000, 4096, 65537 };
    static final int[] IVALS = { 0, -1, 7, 0x01010101, 0x01010102, 0x7f7f7f7f, 0x80808080 };
    static final byte[] BVALS = { 0, 1, -1, 127, -128 };

    static long round(int r) {
        long h = r;
        for (int size : SIZES) {
            // byte[]: Arrays.fill, the whole array and a range
            for (byte v : BVALS) {
                byte[] a = new byte[size + 2];
                a[0] = 9; a[a.length - 1] = 9;
                Arrays.fill(a, 1, size + 1, v);
                check(a[0] == 9 && a[a.length - 1] == 9, "byte range guard cells size " + size);
                for (int i = 1; i <= size; i++) if (a[i] != v) { check(false, "byte range size " + size + " v " + v + " at " + i); break; }
                h = fold(h, Arrays.hashCode(a));
                Arrays.fill(a, v);
                for (byte x : a) if (x != v) { check(false, "byte whole size " + size); break; }
                h = fold(h, Arrays.hashCode(a));
            }
            // int[]: values that are one byte repeated, and values that are not
            for (int v : IVALS) {
                int[] a = new int[size + 2];
                a[0] = 5; a[a.length - 1] = 5;
                Arrays.fill(a, 1, size + 1, v);
                check(a[0] == 5 && a[a.length - 1] == 5, "int range guard cells size " + size);
                for (int i = 1; i <= size; i++) if (a[i] != v) { check(false, "int range size " + size + " v " + v + " at " + i); break; }
                h = fold(h, Arrays.hashCode(a));
                loopFillInts(a, 0, a.length, v);
                for (int x : a) if (x != v) { check(false, "int loop size " + size + " v " + v); break; }
                h = fold(h, Arrays.hashCode(a));
            }
            // char[] and short[]
            char[] c = new char[size];
            Arrays.fill(c, (char) 0x4141);
            for (char x : c) if (x != 0x4141) { check(false, "char size " + size); break; }
            loopFillChars(c, 0, size, (char) 0x4142);
            for (char x : c) if (x != 0x4142) { check(false, "char loop size " + size); break; }
            h = fold(h, Arrays.hashCode(c));
            short[] s = new short[size];
            Arrays.fill(s, (short) -1);
            for (short x : s) if (x != -1) { check(false, "short size " + size); break; }
            loopFillShorts(s, 0, size, (short) 0x0102);
            for (short x : s) if (x != 0x0102) { check(false, "short loop size " + size); break; }
            h = fold(h, Arrays.hashCode(s));
        }
        // a range past the end: the in-bounds prefix is written, then ArrayIndexOutOfBoundsException at a.length
        for (int size : SIZES) {
            byte[] a = new byte[size];
            boolean threw = false;
            try {
                loopFillBytes(a, 0, size + 10, (byte) 3);
            } catch (ArrayIndexOutOfBoundsException e) {
                threw = true;
            }
            check(threw, "byte loop past the end did not throw, size " + size);
            for (byte x : a) if (x != 3) { check(false, "byte loop past the end: prefix not written, size " + size); break; }
            h = fold(h, Arrays.hashCode(a));
            int[] b = new int[size];
            threw = false;
            try {
                loopFillInts(b, 0, size + 1, 0);
                loopFillInts(b, 0, size + 1, -1);
            } catch (ArrayIndexOutOfBoundsException e) {
                threw = true;
            }
            check(threw, "int loop past the end did not throw, size " + size);
            h = fold(h, Arrays.hashCode(b));
        }
        // a negative start throws at once, writing nothing
        {
            byte[] a = new byte[200];
            boolean threw = false;
            try { loopFillBytes(a, -1, 200, (byte) 4); } catch (ArrayIndexOutOfBoundsException e) { threw = true; }
            check(threw, "negative start did not throw");
            for (byte x : a) if (x != 0) { check(false, "negative start wrote"); break; }
        }
        // a null array throws NullPointerException when the loop runs, and nothing when it does not
        {
            boolean threw = false;
            try { loopFillBytes(null, 0, 100, (byte) 1); } catch (NullPointerException e) { threw = true; }
            check(threw, "null array did not throw");
            loopFillBytes(null, 5, 5, (byte) 1);
            loopFillBytes(null, 6, 5, (byte) 1);
        }
        // Arrays.fill's own range checks
        {
            int[] a = new int[100];
            boolean threw = false;
            try { Arrays.fill(a, 50, 40, 1); } catch (IllegalArgumentException e) { threw = true; }
            check(threw, "fill from > to did not throw");
            threw = false;
            try { Arrays.fill(a, 0, 101, 1); } catch (ArrayIndexOutOfBoundsException e) { threw = true; }
            check(threw, "fill to > length did not throw");
            for (int x : a) if (x != 0) { check(false, "a failed Arrays.fill wrote"); break; }
        }
        return h;
    }

    static int intArg(String[] args, int i, String prop, int def) {
        if (args.length > i) return Integer.parseInt(args[i]);
        String p = System.getProperty(prop);
        return p != null ? Integer.parseInt(p) : def;
    }

    public static void main(String[] args) {
        int rounds = intArg(args, 0, "fill.rounds", 40);
        int batches = intArg(args, 1, "fill.batches", 10);
        System.out.println("[bench] fixed-work: filltest, " + batches + " batches of " + rounds + " rounds");
        long t0 = System.nanoTime();
        for (int r = 0; r < rounds; r++) sum = fold(sum, round(r));
        System.out.println("[bench] warmup 0 steps in " + ((System.nanoTime() - t0) / 1e6) + " ms (0 ms/step)");
        long total = 0;
        for (int b = 1; b <= batches; b++) {
            long t = System.nanoTime();
            long h = 0;
            for (int r = 0; r < rounds; r++) h = fold(h, round(r));
            total = fold(total, h);
            System.out.println("[filltest] batch " + b + ": hash " + h + ", mismatches so far " + mismatches);
            System.out.println("[bench] batch " + b + "/" + batches + ": " + ((System.nanoTime() - t) / 1e6) + " ms (0 ms/step)");
        }
        System.out.println("[filltest] mismatches " + mismatches + " (must be 0)");
        System.out.println("[bench] mean 0 ms/step over 0 steps; best batch 0 ms/step");
        System.out.println("[bench] checksum " + (total ^ mismatches));
    }
}
