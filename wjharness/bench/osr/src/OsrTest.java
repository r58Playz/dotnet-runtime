// MONO_WASM_JIT_OSR positive control: every phase is a loop whose activation outlives a tier change.
// Phases 1-5, 8-10: methods entered once (interpreter -> JIT at a tier-0 patchpoint). Phases 6-7, 11-12: methods
// warmed to tier 1 by short calls, then one long call (tier 1 -> tier 2 at the countdown). The checksum must equal
// HotSpot's; [bench] lines follow IkvmBenchmarkStarter's format so wj j2d/run --jar drives it.
public class OsrTest {
    static volatile int sink;
    long field;

    static long sum(int[] a) { long s = 0; for (int v : a) s += v; return s; }

    static long longLoop(int n, long seed) {
        long acc = seed; int i32 = 7; double d = 1.5; float f = 2.5f; byte b = 3; char c = 'x'; short sh = 9;
        boolean flag = false; Object o = "s"; int[] arr = new int[64]; StringBuilder sb = new StringBuilder();
        for (int i = 0; i < n; i++) {
            acc = acc * 6364136223846793005L + 1442695040888963407L + i;
            i32 ^= (int) (acc >>> 13); d = d * 1.0000001 + (i & 7); f += 0.25f; b += (byte) i; c += 1; sh -= 3; flag = !flag;
            arr[i & 63] += i32;
            if ((i & 0xFFFFF) == 0) { o = Integer.valueOf(i); sb.append((char) ('a' + (i % 26))); }
        }
        return acc ^ i32 ^ Double.doubleToLongBits(d) ^ Float.floatToIntBits(f) ^ b ^ c ^ sh ^ (flag ? 1 : 0)
            ^ o.hashCode() ^ sb.toString().hashCode() ^ sum(arr);
    }

    static long nested(int n) { long s = 0; for (int i = 0; i < n; i++) { for (int j = 0; j < 1000; j++) { s += (i * 31L) ^ j; } } return s; }

    static long throwsLate(int n) { int[] a = new int[10]; long s = 0; for (int i = 0; i < n; i++) { s += i; if (i == n - 1) a[i] = 1; } return s; }

    static long inTry(int n) { long s = 0; try { for (int i = 0; i < n; i++) s += i ^ (s >>> 3); } finally { sink++; } return s; }

    // loops inside protected ranges: each handler must run exactly once, and an exception thrown after the try must
    // not be caught by that try's catch
    static int fin;
    static long tryFinallyLoop(int n) { long s = 0; try { for (int i = 0; i < n; i++) s += i ^ (s >>> 3); } finally { fin++; } return s + fin; }
    static long tryCatchLoop(int n) {
        long s = 0; int[] a = new int[4];
        try { for (int i = 0; i < n; i++) { s += i; if (i == n - 1) a[i] = 1; } } catch (ArrayIndexOutOfBoundsException e) { s ^= 0x1234; fin += 1000; }
        return s;
    }
    static long throwAfterTry(int n) {
        long s = 0;
        try { for (int i = 0; i < n; i++) s += i; } catch (IllegalStateException e) { s = -1; fin += 100000; }
        if (s > 0) throw new IllegalStateException("after");
        return s;
    }
    static long nestedTry(int n) {
        long s = 0;
        try { try { for (int i = 0; i < n; i++) s += i * 3; } finally { fin += 10; } } finally { fin += 100; }
        return s + fin;
    }

    long instLoop(int n, long k, double dd, float ff, Object tag, int m) {
        for (int i = 0; i < n; i++) field += i ^ (field << 1) ^ k ^ m;
        return field ^ Double.doubleToLongBits(dd) ^ Float.floatToIntBits(ff) ^ tag.hashCode();
    }

    static long work(int n, long x) { long s = x; for (int i = 0; i < n; i++) { s = s * 31 + i; if ((s & 1023) == 7) s ^= i; } return s; }

    static long workThrow(int n, long x) {
        long s = x; Object o = null;
        for (int i = 0; i < n; i++) { s = s * 31 + i; if (i == n - 1 && n > 1000) o.hashCode(); }
        return s;
    }

    static float fwork(int n, float x) { float s = x; for (int i = 0; i < n; i++) { s = s * 0.999f + (i & 3); } return s; }

    static boolean bwork(int n, int x) { int s = x; for (int i = 0; i < n; i++) { s = s * 17 + i; } return (s & 4) != 0; }

    static long rec(int d) { return d <= 0 ? 1 : rec(d - 1) + d; }
    static long recLoop(int n) { long s = 0; for (int i = 0; i < n; i++) s += rec(i & 15); return s; }

    static long gcLoop(int n) {
        Object keep = new long[] { 42 }; long s = 0;
        for (int i = 0; i < n; i++) { Object tmp = new byte[64]; s += ((byte[]) tmp).length; if ((i & 4095) == 0) keep = new long[] { i }; }
        return s + ((long[]) keep)[0];
    }

    static double dloop(int n) { double s = 0; for (int i = 1; i < n; i++) s += 1.0 / i; return s; }

    static long t0;
    static int batch;
    static void done(String what) {
        long now = System.nanoTime();
        batch++;
        System.out.println("[bench] batch " + batch + "/13: " + ((now - t0) / 1000000.0) + " ms (" + what + ")");
        t0 = now;
    }

    // IKVM only: load osrcs.dll (a C# library in this jar) and run its Run1..Run9, printing each result. Not in the checksum.
    static void csPhase() {
        try {
            java.io.InputStream in = OsrTest.class.getResourceAsStream("/osrcs.dll");
            java.io.ByteArrayOutputStream bo = new java.io.ByteArrayOutputStream();
            byte[] buf = new byte[8192]; int r;
            while ((r = in.read(buf)) > 0) bo.write(buf, 0, r);
            byte[] bytes = bo.toByteArray();
            // IKVM's Java reflection fails on cli.System.Reflection.Assembly and cli.System.Type (publishing their members
            // makes an array of a byref-like type); AppDomain's work. So: write the dll to the app's file system and
            // AppDomain.CurrentDomain.ExecuteAssembly it -- its Main prints [osr-cs] lines through Console.
            java.io.File f = new java.io.File("/tmp/osrcs.dll");
            java.io.FileOutputStream fo = new java.io.FileOutputStream(f); fo.write(bytes); fo.close();
            Class<?> adC = Class.forName("cli.System.AppDomain");
            Object ad = adC.getMethod("get_CurrentDomain").invoke(null);
            Object rc = adC.getMethod("ExecuteAssembly", String.class).invoke(ad, f.getAbsolutePath());
            System.out.println("[osr-cs] exit " + rc);
        } catch (Throwable t) {
            System.out.println("[osr-cs] unavailable: " + t);
            Throwable c = t; while (c.getCause() != null) c = c.getCause();
            java.io.StringWriter sw = new java.io.StringWriter(); c.printStackTrace(new java.io.PrintWriter(sw));
            for (String l : sw.toString().split("\n")) System.out.println("[osr-cs]   " + l);
        }
    }

    public static void main(String[] args) {
        long cs = 0;
        System.out.println("[bench] fixed-work: osr control");
        t0 = System.nanoTime();
        System.out.println("[bench] warmup 0 steps in 0 ms (0 ms/step)");
        cs ^= longLoop(30000000, 1); done("interp: mixed locals");
        cs = cs * 3 ^ nested(20000); done("interp: nested");
        try { cs ^= throwsLate(5000000); } catch (ArrayIndexOutOfBoundsException e) { cs = cs * 5 ^ 0x5a5a; } done("interp: late throw");
        cs = cs * 7 ^ inTry(5000000);
        cs = cs * 3 ^ tryFinallyLoop(5000000);
        cs = cs * 3 ^ tryCatchLoop(5000000);
        try { cs ^= throwAfterTry(5000000); } catch (IllegalStateException e) { cs = cs * 3 ^ 0x99; }
        cs = cs * 3 ^ nestedTry(5000000);
        cs = cs * 3 ^ fin; done("interp: loops in try / catch / finally");
        cs = cs * 11 ^ new OsrTest().instLoop(10000000, 99L, 2.75, 1.25f, "tag", 13); done("interp: instance, mixed args");
        for (int k = 0; k < 600; k++) cs ^= work(40, k); done("tier 1 warm");
        cs = cs * 13 ^ work(200000000, 3); done("tier 1 -> 2: long");
        cs = cs * 17 ^ recLoop(2000000); done("interp: recursion in the body");
        cs = cs * 19 ^ gcLoop(5000000); done("interp: allocation, refs");
        cs = cs * 23 ^ Double.doubleToLongBits(dloop(20000000)); done("interp: double result");
        for (int k = 0; k < 600; k++) { cs ^= workThrow(40, k); cs ^= Float.floatToIntBits(fwork(40, k)); cs ^= bwork(40, k) ? 1 : 2; }
        try { cs ^= workThrow(100000000, 5); } catch (NullPointerException e) { cs = cs * 29 ^ 0x77; } done("tier 1 -> 2: late throw");
        cs = cs * 31 ^ Float.floatToIntBits(fwork(100000000, 1.5f)); cs = cs * 37 ^ (bwork(100000000, 9) ? 3 : 4); done("tier 1 -> 2: float, boolean");
        csPhase(); done("C#: osrcs.dll through cli.System.Reflection");
        System.out.println("[bench] mean 0 ms/step over 0 steps; best batch 0 ms/step");
        System.out.println("[bench] checksum " + cs);
    }
}
