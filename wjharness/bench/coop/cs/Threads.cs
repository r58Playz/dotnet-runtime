using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.Linq;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;

// Ordinary .NET threading with nothing browser-specific in it, so the same checks hold for the threaded runtime (workers) and for
// WasmCoopThreads (coroutines of one realm). What only the latter promises is behind Coop.
static class Threads
{
	public static readonly bool Coop = Environment.GetEnvironmentVariable("COOPTEST_COOP") == "1";
	public static string Who = "";
	public static int Failed;

	public static void Check(bool ok, string what)
	{
		Console.WriteLine((ok ? "ok    " : "FAIL  ") + Who + what);
		if (!ok)
			Failed++;
	}

	private static int Main()
	{
		Console.WriteLine($"{RuntimeInformation.FrameworkDescription}, main thread {Environment.CurrentManagedThreadId}, ProcessorCount {Environment.ProcessorCount}");
		RoundRobin();
		Sleeping();
		PingPong();
		Queue();
		Pool();
		CollectWhileOthersAllocate();
		Finalizers();
		SwitchInFinally();
		Preemption();
		Sharing();
		HandoffsBesideBusyThreads();
		Foreground();
		CollectPreempted();
		Exceptions();
		MailAfterExit();
		if (Coop)
			Failed += Forks.Run();
		Console.WriteLine(Failed == 0 ? "ALL CHECKS PASSED" : $"{Failed} FAILED");
		return Failed;
	}

	public static Thread[] Start(int count, Action<int> body)
	{
		var threads = Enumerable.Range(0, count).Select(id => new Thread(() => body(id)) { Name = "w" + id }).ToArray();
		foreach (var t in threads)
			t.Start();
		return threads;
	}

	public static void Join(Thread[] threads)
	{
		foreach (var t in threads)
			t.Join();
	}

	[ThreadStatic] private static int own;

	private static void RoundRobin()
	{
		object gate = new();
		int turn = 0, wrong = 0;
		var time = Stopwatch.StartNew();
		Join(Start(16, id =>
		{
			own = id;
			for (int i = 0; i < 50; i++)
			{
				lock (gate)
				{
					while (turn % 16 != id)
						Monitor.Wait(gate);
					turn++;
					Monitor.PulseAll(gate);
				}
				if (own != id)
					Interlocked.Increment(ref wrong);
				if (i % 10 == 0)
					Thread.Yield();
			}
		}));
		Check(turn == 800 && wrong == 0, $"16 threads take turns with Monitor.Wait and PulseAll, each with its own thread static ({time.ElapsedMilliseconds} ms)");
	}

	private static void Sleeping()
	{
		var time = Stopwatch.StartNew();
		Thread.Sleep(50);
		Check(time.ElapsedMilliseconds is >= 45 and < 200, $"Thread.Sleep(50) took {time.ElapsedMilliseconds} ms");
		using var fired = new ManualResetEventSlim();
		using var timer = new Timer(_ => fired.Set(), null, 20, Timeout.Infinite);
		Check(fired.Wait(2000), "a timer fires");
	}

	private static void PingPong()
	{
		const int N = 20000;
		using SemaphoreSlim ping = new(0), pong = new(0);
		var other = Start(1, _ =>
		{
			for (int i = 0; i < N; i++)
			{
				ping.Wait();
				pong.Release();
			}
		});
		var time = Stopwatch.StartNew();
		for (int i = 0; i < N; i++)
		{
			ping.Release();
			pong.Wait();
		}
		double each = time.Elapsed.TotalMicroseconds / (2 * N);
		Join(other);
		Check(true, $"{2 * N} semaphore handoffs, {each:F2} us each");
	}

	private static void Queue()
	{
		var queue = new BlockingCollection<int>(8);
		long sum = 0;
		var consumers = Start(4, _ =>
		{
			foreach (int v in queue.GetConsumingEnumerable())
				Interlocked.Add(ref sum, v);
		});
		for (int i = 0; i < 5000; i++)
			queue.Add(i);
		queue.CompleteAdding();
		Join(consumers);
		Check(sum == 12497500, "a BlockingCollection with 4 consumers");
	}

	private static void Pool()
	{
		var tasks = Enumerable.Range(0, 50).Select(i => Task.Run(async () =>
		{
			await Task.Delay(i % 7);
			Thread.Sleep(1);
			return i;
		})).ToArray();
		Task.WaitAll(tasks);
		Check(tasks.Sum(t => t.Result) == 1225, "50 tasks with Task.Delay on the thread pool, and a blocking WaitAll");
	}

	// each thread's strings are reachable from its own stack alone
	public static int AllocateAndVerify(int id, int count)
	{
		int wrong = 0;
		var keep = new object[64];
		for (int i = 0; i < count; i++)
		{
			var s = new string((char)('a' + id), 40 + i % 50);
			keep[i % 64] = s;
			if (i % 500 == 0)
				Thread.Yield();
			if (i == count - 1)
				GC.Collect();
			if (((string)(keep[i * 7 % 64] ?? s))[0] != 'a' + id)
				wrong++;
		}
		return wrong;
	}

	private static void CollectWhileOthersAllocate()
	{
		int minor = GC.CollectionCount(0), major = GC.CollectionCount(1), wrong = 0;
		Join(Start(8, id => Interlocked.Add(ref wrong, AllocateAndVerify(id, 40000))));
		minor = GC.CollectionCount(0) - minor;
		major = GC.CollectionCount(1) - major;
		Check(wrong == 0 && minor > 0 && major > 0, $"{minor} minor and {major} major collections under 8 allocating threads, {wrong} wrong reads");
	}

	private sealed class Finalized
	{
		public static int Count;
		~Finalized() => Interlocked.Increment(ref Count);
	}

	[MethodImpl(MethodImplOptions.NoInlining)]
	private static void MakeGarbage()
	{
		for (int i = 0; i < 200; i++)
			new Finalized();
	}

	public static void Finalizers()
	{
		int before = Finalized.Count;
		MakeGarbage();
		for (int i = 0; i < 20 && Finalized.Count == before; i++)
		{
			GC.Collect();
			GC.WaitForPendingFinalizers();
			Thread.Sleep(1);
		}
		Check(Finalized.Count > before, "the finalizer thread runs");
	}

	private static void SwitchInFinally()
	{
		string caught = null;
		Join(Start(1, _ =>
		{
			try
			{
				try { throw new InvalidOperationException("x"); }
				finally { Thread.Sleep(2); }
			}
			catch (InvalidOperationException e) { caught = e.Message; }
		}));
		Check(caught == "x", "a thread switch in a finally with an exception in flight");
	}

	private static long Count(ref bool stop)
	{
		long n = 0;
		while (!Volatile.Read(ref stop))
			n++;
		return n;
	}

	// The loops from here on never wait: the others run only if the CPU is taken from them.
	private static void Preemption()
	{
		bool stop = false;
		var busy = Start(1, _ => Count(ref stop));
		var time = Stopwatch.StartNew();
		Thread.Sleep(30);
		long took = time.ElapsedMilliseconds;
		Volatile.Write(ref stop, true);
		Check(busy[0].Join(5000) && took < 200, $"Thread.Sleep(30) beside a busy loop took {took} ms");
	}

	private static void Sharing()
	{
		CountEach(3, () => Thread.Sleep(300)); // compiled from here on, for each of them
		var counts = CountEach(3, () => Thread.Sleep(300));
		Check(!Coop || counts.Min() * 3 > counts.Max(), $"three busy threads share the CPU: {string.Join(" / ", counts)}");
	}

	private static void HandoffsBesideBusyThreads()
	{
		const int Ms = 500;
		long alone = CountEach(2, () => Thread.Sleep(Ms)).Sum();
		int trips = 0;
		long beside = CountEach(2, () =>
		{
			bool stop = false;
			using SemaphoreSlim ping = new(0), pong = new(0);
			var other = Start(1, _ =>
			{
				for (;;)
				{
					ping.Wait();
					if (Volatile.Read(ref stop))
						return;
					pong.Release();
				}
			});
			var time = Stopwatch.StartNew();
			for (; time.ElapsedMilliseconds < Ms; trips++)
			{
				ping.Release();
				pong.Wait();
			}
			Volatile.Write(ref stop, true);
			ping.Release();
			Join(other);
		}).Sum();
		Check(!Coop || trips > 200 && beside * 5 > alone, $"{trips} handoffs there and back in {Ms} ms beside two busy threads, which did {beside * 100 / alone}% of what they do alone");
	}

	[DllImport("cooptest")]
	private static extern void mono_wasm_coop_foreground(int share);

	// A thread that draws: some 10 ms of work a frame, and a short wait. Beside three busy ones it has a turn in four, or, as the
	// foreground, two in three.
	private static void Foreground()
	{
		const int Ms = 600;
		long rate = CountEach(1, () => Thread.Sleep(200))[0] / 200;
		int Frames(bool foreground)
		{
			int frames = 0;
			Join(Start(1, _ =>
			{
				if (foreground)
					mono_wasm_coop_foreground(3);
				for (var time = Stopwatch.StartNew(); time.ElapsedMilliseconds < Ms; frames++)
				{
					Work(rate * 10);
					Thread.Sleep(2);
				}
			}));
			return frames;
		}
		long alone = CountEach(3, () => Thread.Sleep(Ms)).Sum();
		int among = 0, before = 0;
		CountEach(3, () => among = Frames(false));
		long beside = CountEach(3, () => before = Frames(true)).Sum();
		Check(!Coop || before * 2 > among * 3 && beside * 6 > alone, $"{among} frames beside three busy threads, {before} as the foreground; they did {beside * 100 / alone}% of what they do alone");
	}

	private static long Work(long times)
	{
		bool stop = false;
		long n = 0;
		while (n < times && !Volatile.Read(ref stop))
			n++;
		return n;
	}

	// how far each of so many busy threads gets while `beside` runs
	private static long[] CountEach(int threads, Action beside)
	{
		bool stop = false;
		var counts = new long[threads];
		var busy = Start(threads, id => counts[id] = Count(ref stop));
		beside();
		Volatile.Write(ref stop, true);
		Join(busy);
		return counts;
	}

	// threads that lost the CPU anywhere at all, with references in locals only
	private static void CollectPreempted()
	{
		bool stop = false;
		int wrong = 0;
		var threads = Start(4, _ =>
		{
			object o = new int[16];
			for (long n = 0; !Volatile.Read(ref stop); n++)
			{
				var pair = Tuple.Create(o, n);
				if (((int[])pair.Item1).Length != 16 || pair.Item2 != n)
					Interlocked.Increment(ref wrong);
				if ((n & 1023) == 0)
					o = new int[16];
			}
		});
		for (int i = 0; i < 20; i++)
		{
			GC.Collect();
			Thread.Sleep(1);
		}
		Volatile.Write(ref stop, true);
		Join(threads);
		Check(wrong == 0, "20 full collections over 4 preempted threads");
	}

	private static int Throw(int depth, string what) => depth == 0 ? throw new InvalidOperationException(what) : Throw(depth - 1, what) + 1;

	private static void Exceptions()
	{
		int caught = 0;
		Join(Start(8, id =>
		{
			for (int i = 0; i < 300; i++)
			{
				try
				{
					try { Throw(i % 20, "of " + id); }
					finally
					{
						if (i % 50 == 0)
							Thread.Sleep(1);
					}
				}
				catch (InvalidOperationException e) when (e.Message == "of " + id) { Interlocked.Increment(ref caught); }
			}
		}));
		Check(caught == 2400, $"{caught} of 2400 exceptions in 8 threads caught by the thread that threw");
	}

	[DllImport("cooptest")]
	private static extern int cooptest_mail_after_exit();

	private static void MailAfterExit()
	{
		int late = 0;
		for (int i = 0; i < 5; i++)
			late += Math.Abs(cooptest_mail_after_exit());
		Check(late == 0, "a thread that has exited is not asked for the mail it got before");
	}
}
