// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

namespace System.Threading
{
    public static partial class ThreadPool
    {
        /// <summary>
        /// Called by the runtime in a forked child of a program with coop threads (mono/mini/fork-wasm.c), on the thread that
        /// forked. The other threads that were inside something when it did are gone, the pool's own among them. What was
        /// queued is still queued, and runs in the child as well.
        /// </summary>
        /// <param name="threads">The managed threads there were beside this one.</param>
        internal static void ResetAfterFork(Thread[] threads)
        {
            foreach (Thread thread in threads)
            {
                if (!thread.IsAlive)
                {
                    thread._waitInfo?.ResetAfterFork();
                }
            }

            PortableThreadPool.ThreadPoolInstance.ResetAfterFork();
            TimerQueue.ResetAfterFork();
        }
    }

    internal sealed partial class PortableThreadPool
    {
        internal void ResetAfterFork()
        {
            _separated.counts.NumProcessingWork = 0;
            _separated.counts.NumExistingThreads = 0;
            _separated._hasOutstandingThreadRequest = 0;
            _numThreadsBeingKeptAlive = 0;
            _numBlockedThreads = 0;
            _numThreadsAddedDueToBlocking = 0;
            _pendingBlockingAdjustment = PendingBlockingAdjustment.None;
            _waitThreadsHead = null;
            WorkerThread.ResetAfterFork();
            GateThread.ResetAfterFork(this);

            // for what is in the queues
            EnsureWorkerRequested();
        }

        private static partial class WorkerThread
        {
            internal static void ResetAfterFork() => s_semaphore.ResetAfterFork();
        }
    }
}
