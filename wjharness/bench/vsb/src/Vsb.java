// Store-buffer (Dekker) litmus for Java volatile semantics under IKVM + the wasm JIT. Two threads, each round (one pair
// runs every test, by round % 3):
//   T1: store X (volatile), then load Y (volatile)        T2: store Y (volatile), then load X (volatile)
// Java forbids r1 == 0 && r2 == 0 (all four accesses are synchronization actions in one total order).
//   test "vh":    X is an int[] element written with a VarHandle setVolatile and read with getVolatile (IKVM's array
//                 intrinsic: a plain stelem / ldelem and barriers), Y a volatile instance field. T1's StoreLoad is the barrier
//                 IKVM keeps after the unprefixed stelem (CodeEmitter.EmitMemoryBarrierKeep); T2 is the shape IKVM's
//                 CodeEmitter.RemoveRedundantMemoryBarriers must not merge (a volatile store, a load, a barrier).
//   test "field": both volatile instance fields. Since 2026-12-08 a volatile read carries no barrier (the IKVM fork's
//                 RuntimeSimpleJavaField.EmitGetImpl): the StoreLoad is the barrier after each volatile store. (Before,
//                 the wasm JIT's MONO_WASM_JIT_VOLATILE_LOAD=4 unfenced this test as its positive control; removed then.)
//   test "plain": both plain instance fields -- the harness's positive control: x86 reorders a store after a later load, so a
//                 harness that never counts a forbidden outcome here cannot see the bug the other tests look for.
// The fields are Vsb's own: under IKVM's lazy class loading a field of a class not yet loaded when t1 / t2 link (a nested
// class's, 2026-12-07) is reached through a dynamic binder, a call with its own fence, until IKVM relinks the method -- and
// a long-running t2 kept that generation-1 body (one module captured), so the volatile tests could not fail.
// Prints [bench] lines in IkvmBenchmarkStarter's format (wj j2d/run --jar vsb.jar drives it); the checksum is the number
// of forbidden outcomes, which must be 0. Args (or -Dvsb.rounds / -Dvsb.batches): rounds per batch, batches.
import java.lang.invoke.MethodHandles;
import java.lang.invoke.VarHandle;

public class Vsb {
    static final VarHandle AA = MethodHandles.arrayElementVarHandle(int[].class);
    static final int[] X = new int[1];
    /* instance fields: a static's access can carry a class-init check or address arithmetic between the barrier and the
     * load, which keeps the fence whatever the mode; the hot real cases are instance fields (PalettedContainer.data) */
    volatile int y, fx;
    int px, py;
    static final Vsb s = new Vsb();
    static volatile int go, doneA, doneB;
    static int r1, r2;

    /* One thread pair runs all three tests, round by round (round % 3), so they compare on the same cores at the same
     * time: a pair per test let thread placement (HT siblings share an L1) decide each test's rate (2026-12-07). */
    static void t1(int rounds) {
        for (int round = 1; round <= rounds; round++) {
            while (go != round) { }
            int m = round % 3;
            Vsb o = s;
            int[] x = X;
            if (m == 1) {
                o.fx = 1;
                r1 = o.y;
            } else if (m == 2) {
                o.px = 1;
                r1 = o.py;
            } else {
                AA.setVolatile(x, 0, 1);
                r1 = o.y;
            }
            doneA = round;
        }
    }

    static void t2(int rounds) {
        for (int round = 1; round <= rounds; round++) {
            while (go != round) { }
            int m = round % 3;
            Vsb o = s;
            int[] x = X;
            if (m == 1) {
                o.y = 1;
                r2 = o.fx;
            } else if (m == 2) {
                o.py = 1;
                r2 = o.px;
            } else {
                o.y = 1;
                r2 = (int) AA.getVolatile(x, 0);
            }
            doneB = round;
        }
    }

    /* forbidden outcomes by test: [0] vh, [1] field, [2] plain; ROUNDS rounds of each */
    static long[] run(int rounds) throws InterruptedException {
        int n = rounds * 3;
        go = 0; doneA = 0; doneB = 0;
        Thread a = new Thread(() -> t1(n), "vsb-t1");
        Thread b = new Thread(() -> t2(n), "vsb-t2");
        a.start(); b.start();
        long[] forbidden = new long[3];
        for (int round = 1; round <= n; round++) {
            AA.setVolatile(X, 0, 0);
            s.fx = 0;
            s.y = 0;
            s.px = 0;
            s.py = 0;
            go = round;
            while (doneA != round || doneB != round) { }
            if (r1 == 0 && r2 == 0)
                forbidden[round % 3]++;
        }
        a.join(); b.join();
        return forbidden;
    }

    static int intArg(String[] args, int i, String prop, int def) {
        if (args.length > i) return Integer.parseInt(args[i]);
        String p = System.getProperty(prop);
        return p != null ? Integer.parseInt(p) : def;
    }

    public static void main(String[] args) throws InterruptedException {
        int rounds = intArg(args, 0, "vsb.rounds", 200000);
        int batches = intArg(args, 1, "vsb.batches", 10);
        System.out.println("[bench] fixed-work: vsb, " + batches + " batches of " + rounds + " rounds a test");
        long t0 = System.nanoTime();
        run(20000);
        System.out.println("[bench] warmup 0 steps in " + ((System.nanoTime() - t0) / 1e6) + " ms (0 ms/step)");
        long totalVh = 0, totalField = 0, totalPlain = 0;
        for (int i = 1; i <= batches; i++) {
            long t = System.nanoTime();
            long[] f = run(rounds);
            long fv = f[0], ff = f[1], fp = f[2];
            totalVh += fv; totalField += ff; totalPlain += fp;
            System.out.println("[vsb] batch " + i + ": vh forbidden " + fv + ", field forbidden " + ff + " of " + rounds
                + " (plain control: " + fp + ")");
            System.out.println("[bench] batch " + i + "/" + batches + ": " + ((System.nanoTime() - t) / 1e6) + " ms (0 ms/step)");
        }
        System.out.println("[vsb] total: vh forbidden " + totalVh + ", field forbidden " + totalField + " of " + ((long) rounds * batches)
            + " (plain control: " + totalPlain + "; 0 there means this harness could not see a reordering)");
        System.out.println("[bench] mean 0 ms/step over 0 steps; best batch 0 ms/step");
        System.out.println("[bench] checksum " + (totalVh + totalField));
    }
}
