package wjbench.mctick;

import java.util.concurrent.ForkJoinPool;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.locks.LockSupport;
import net.minecraft.util.Util;

/*
 * mcgen on the JVM arms (HotSpot, ours, IKVM on CoreCLR): Minecraft's BACKGROUND executor runs on the bench thread, as
 * every executor does on the TeaVM arm (src-teavm's GenPool is empty).
 *
 * client.jar is signed, so nothing can be put into a net.minecraft package ahead of it (the JVM refuses a class whose
 * signer differs from its package's). Instead: max.bg.threads=1 gives Util's background ForkJoinPool one worker
 * (Util.maxAllowedExecutorThreads), capture() parks that worker inside a task of its own, so the pool can start no
 * other (its parallelism is spent, and a plain park is not a ForkJoinPool managed block, which would compensate), and
 * drain() runs whatever is queued on the calling thread through ForkJoinPool.awaitQuiescence, which from a thread
 * outside the pool polls the pool's queues and runs their tasks. Boot runs before capture(), on the one worker.
 *
 * Only the background executor: the IO pool keeps its threads, because worldgen JOINS IO futures
 * (StructureCheck.tryLoadFromStorage) and a queue this thread drains would deadlock there. Worldgen also joins two
 * background futures of its own, which would: ChunkGeneratorStructureState.getRingPositionsFor (futures made at level
 * load, done before the worker takes the parking task: the pool is FIFO), and IOWorker.isOldChunkAround (Blender.of, at
 * biomes and noise), which scans a region for old chunks through Util.backgroundExecutor() and joins it, once per
 * region file; Mcgen.Corridor.prewarm fills that cache before each batch through offThread(). A join this misses hangs
 * the run (the batch never ends), it does not change what is measured.
 */
final class GenPool {
    private GenPool() {
    }

    private static ForkJoinPool pool;
    private static volatile Thread parked;
    private static volatile boolean release;
    static long drains;
    static long offThread;

    /* first thing in main, before Util's class initializer reads the property */
    static void init() {
        System.setProperty("max.bg.threads", "1");
    }

    static void capture() throws InterruptedException {
        pool = (ForkJoinPool) Util.backgroundExecutor().service();
        pool.execute(() -> {
            parked = Thread.currentThread();
            while (!release) {
                LockSupport.park(GenPool.class);
            }
        });
        long t0 = System.nanoTime();
        while (parked == null) {
            if (System.nanoTime() - t0 > 120_000_000_000L) {
                throw new IllegalStateException("the background pool's worker never took the parking task: " + pool);
            }
            Thread.sleep(1);
        }
        Mctick.log("[mcgen] background pool captured: " + pool.getParallelism() + " worker(s), parked " + parked.getName()
                + "; " + pool);
    }

    /* runs every queued background task on this thread; returns a positive number if any was queued */
    static int drain() {
        if (pool == null) {
            return 0;
        }
        int rounds = 0;
        while (pool.getQueuedSubmissionCount() + pool.getQueuedTaskCount() > 0 && rounds < 1_000_000) {
            pool.awaitQuiescence(0, TimeUnit.NANOSECONDS);
            ++rounds;
            ++drains;
        }
        return rounds;
    }

    /* Runs `call` on a thread of its own while this thread drains the pool, for a call that joins a background future
     * (outside any timed section): the join waits on a task only this thread runs. */
    static void offThread(Runnable call) throws InterruptedException {
        Throwable[] failure = new Throwable[1];
        Thread t = new Thread(() -> {
            try {
                call.run();
            } catch (Throwable e) {
                failure[0] = e;
            }
        }, "mcgen-offthread");
        t.setDaemon(true);
        t.start();
        long t0 = System.nanoTime();
        while (t.isAlive()) {
            if (drain() == 0) {
                t.join(0, 200_000);
            }
            if (System.nanoTime() - t0 > 300_000_000_000L) {
                throw new IllegalStateException("an off-thread call did not finish in 300 s");
            }
        }
        ++offThread;
        if (failure[0] != null) {
            throw new IllegalStateException("off-thread call failed", failure[0]);
        }
    }

    /* -Dmcgen.codelist=<file> (HotSpot): after the window, the JIT's compiled methods and their code ranges
     * ("Compiler.codelist" through the in-process DiagnosticCommand MBean; an attach from outside fails once xctrace has
     * attached), so a sampled profile can name HotSpot's code on macOS, which has no -XX:+DumpPerfMapAtExit. */
    static void afterWindow() {
        String file = System.getProperty("mcgen.codelist");
        if (file == null) {
            return;
        }
        try {
            Object out = java.lang.management.ManagementFactory.getPlatformMBeanServer().invoke(
                    new javax.management.ObjectName("com.sun.management:type=DiagnosticCommand"), "compilerCodelist",
                    new Object[] { new String[0] }, new String[] { String[].class.getName() });
            java.nio.file.Files.writeString(java.nio.file.Paths.get(file), String.valueOf(out));
            Mctick.log("[mcgen] compiled-method list written to " + file);
        } catch (Throwable e) {
            Mctick.log("[mcgen] compiled-method list failed: " + e);
        }
    }

    static void releaseWorker() {
        release = true;
        Thread t = parked;
        if (t != null) {
            LockSupport.unpark(t);
        }
    }

    static String stats() {
        return pool == null ? "background pool not captured"
                : "background pool: " + drains + " drains on the bench thread, " + offThread + " off-thread calls; " + pool;
    }
}
