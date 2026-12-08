// Thread-exit stress for the wasm JIT's per-thread state (2026-12-08): many short-lived threads, each running a hot
// megamorphic loop (inline-cache misses, and while the loop is still interpreted an OSR transfer -- both give the thread
// GC roots in JIT state), then exiting, while an allocator thread keeps the GC lock contended with large arrays. Before
// runtime 805a72aa1ee the pthread-exit destructor deregistered those roots after mono had detached the thread, and a
// contended GC lock then sent it into a GC-safe transition on a detached MonoThreadInfo: `Cannot transition thread ...
// from STARTING with DO_BLOCKING`, and that worker spun at 100% of a core. Read the log for that line (must be absent)
// and `[wasm-jit memory] ... roots_leaked=` (roots the destructor still found; 0 expected for Java threads).
// Prints [bench] lines in IkvmBenchmarkStarter's format (wj j2d/run --jar texit.jar drives it). The checksum is
// deterministic. Args (or -Dtexit.threads / -Dtexit.batches): threads per batch, batches.
public class TExit {
    interface Shape { int area(int k); }
    static final class A implements Shape { public int area(int k) { return k + 1; } }
    static final class B implements Shape { public int area(int k) { return k * 2; } }
    static final class C implements Shape { public int area(int k) { return k ^ 3; } }
    static final class D implements Shape { public int area(int k) { return k - 4; } }

    static volatile boolean stop;
    static volatile long junk;

    static int work(int n, int seed) {
        Shape[] s = { new A(), new B(), new C(), new D() };
        int acc = seed;
        for (int i = 0; i < n; i++)
            acc += s[(i * 7 + seed) & 3].area(i & 15);
        return acc;
    }

    static int intArg(String[] args, int i, String prop, int def) {
        if (args.length > i) return Integer.parseInt(args[i]);
        String p = System.getProperty(prop);
        return p != null ? Integer.parseInt(p) : def;
    }

    public static void main(String[] args) throws Exception {
        int perBatch = intArg(args, 0, "texit.threads", 40);
        int batches = intArg(args, 1, "texit.batches", 10);
        System.out.println("[bench] fixed-work: texit, " + batches + " batches of " + perBatch + " threads");
        Thread alloc = new Thread(() -> {
            long h = 0;
            while (!stop) {
                int[] big = new int[1 << 16];   // 256 KB: a large-object allocation, under the GC lock
                big[big.length - 1] = (int) h;
                h += big[big.length - 1] + 1;
            }
            junk = h;
        }, "texit-alloc");
        alloc.setDaemon(true);
        alloc.start();
        long total = 0;
        long t0 = System.nanoTime();
        for (int b = 0; b <= batches; b++) {
            long t = System.nanoTime();
            final int[] out = new int[perBatch];
            for (int k = 0; k < perBatch; k++) {
                final int idx = k;
                Thread th = new Thread(() -> out[idx] = work(200000, idx), "texit-" + b + "-" + k);
                th.start();
                if ((k & 3) == 3) th.join();   // a few alive at once, so exits overlap starts
                else th.join(1);
            }
            Thread.sleep(50);
            for (Thread th : Thread.getAllStackTraces().keySet())
                if (th.getName().startsWith("texit-" + b + "-")) th.join();
            long h = 0;
            for (int v : out) h = h * 31 + v;
            if (b == 0) {
                System.out.println("[bench] warmup 0 steps in " + ((System.nanoTime() - t0) / 1e6) + " ms (0 ms/step)");
                continue;
            }
            total = total * 31 + h;
            System.out.println("[bench] batch " + b + "/" + batches + ": " + ((System.nanoTime() - t) / 1e6) + " ms (0 ms/step)");
        }
        stop = true;
        System.out.println("[bench] mean 0 ms/step over 0 steps; best batch 0 ms/step");
        System.out.println("[bench] checksum " + total);
    }
}
