package wjbench.mctick;

/*
 * mcgen on the TeaVM arm: every executor already posts to the one queue Platform.drainBackground() runs (mctick's
 * src-teavm), so there is nothing to capture. The JVM arms' version (src-jvm) says what it does there.
 */
final class GenPool {
    private GenPool() {
    }

    static void init() {
    }

    static void capture() {
    }

    static int drain() {
        return 0;
    }

    static void offThread(Runnable call) {
        call.run();
    }

    static void afterWindow() {
    }

    static void releaseWorker() {
    }

    static String stats() {
        return "background: TeaVM's one queue";
    }
}
