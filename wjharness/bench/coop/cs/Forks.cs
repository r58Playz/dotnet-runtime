using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.JavaScript;
using System.Threading;
using System.Threading.Tasks;
using static Threads;

static partial class Js
{
	[JSImport("globalThis.cooptest.addOne")]
	[return: JSMarshalAs<JSType.Function<JSType.Number, JSType.Number>>]
	public static partial Func<int, int> AddOne();

	[JSImport("globalThis.cooptest.object")]
	public static partial JSObject Object();

	[JSImport("globalThis.Math.max")]
	public static partial int Max(int a, int b);

	[JSImport("globalThis.Math.min")]
	public static partial int Min(int a, int b);
}

// mono_wasm_fork: the child is this program's heap in a worker, with the one thread that forked. The parent parks a thread on each
// kind of wait first, so that the child finds locks, events and queues that threads it does not have are waiting on or holding.
static unsafe class Forks
{
	[DllImport("cooptest")]
	private static extern int cooptest_mount_opfs([MarshalAs(UnmanagedType.LPUTF8Str)] string path);
	[DllImport("cooptest")]
	private static extern int mono_wasm_fork(delegate* unmanaged<IntPtr, int> child, IntPtr arg, int timeoutMs);
	[DllImport("cooptest")]
	private static extern int mono_wasm_fork_wait(int pid, int* code, int timeoutMs);
	[DllImport("cooptest")]
	private static extern int mono_wasm_ipc_send(int pid, int channel, byte* data, int length);
	[DllImport("cooptest")]
	private static extern int mono_wasm_ipc_receive(int pid, int channel, byte** data, int timeoutMs);

	private const int Parent = 0, ToChild = 1, ToParent = 2, Work = 3, Unused = 9, ETIMEDOUT = 73, ExitCode = 7;

	private static int Send(int pid, int channel, byte[] data)
	{
		fixed (byte* p = data)
			return mono_wasm_ipc_send(pid, channel, p, data.Length);
	}

	private static byte[] Receive(int pid, int channel, int timeoutMs, out int result)
	{
		byte* p;
		result = mono_wasm_ipc_receive(pid, channel, &p, timeoutMs);
		if (result < 0)
			return null;
		var data = new Span<byte>(p, result).ToArray();
		NativeMemory.Free(p);
		return data;
	}

	// Heap to take first, in MB, so that everything after it, stacks as well, is at addresses above 2 GB
	private static readonly string high = Environment.GetEnvironmentVariable("COOPTEST_HIGH");

	public static int Run()
	{
		Failed = 0;
		Files();
		forker = new Thread(InParent) { Name = "forker" };
		forker.Start();
		forker.Join();
		return Failed;
	}

	// A file call is proxied to WasmFS's thread, and the caller waits for it with its context linked by address.
	private static void Files()
	{
		if (high != null)
			NativeMemory.Alloc((nuint)int.Parse(high) << 20);
		int mounted = cooptest_mount_opfs("/opfs");
		Check(mounted == 0, $"OPFS mounted ({mounted})");
		if (mounted != 0)
			return;
		var time = Stopwatch.StartNew();
		int wrong = 0;
		long stack = 0;
		var threads = Start(8, id =>
		{
			int local;
			Interlocked.Exchange(ref stack, (long)(nuint)(&local));
			var dir = "/opfs/t" + id;
			try
			{
				for (int i = 0; i < 25; i++)
				{
					Directory.CreateDirectory($"{dir}/a{i}");
					if (!Directory.Exists($"{dir}/a{i}") || File.Exists($"{dir}/b{i}") || Directory.GetDirectories(dir).Length != 1)
						Interlocked.Increment(ref wrong);
					Directory.Delete($"{dir}/a{i}");
				}
			}
			catch (Exception e)
			{
				Interlocked.Increment(ref wrong);
				Console.WriteLine(e);
			}
		});
		bool done = threads.All(t => t.Join(20000));
		Check(done && wrong == 0 && (high == null || stack >= 1L << 31),
			$"8 threads with stacks near {stack >> 20} MB make, list and delete directories ({wrong} wrong, {time.ElapsedMilliseconds} ms)");
	}

	// ---- what parent and child both have

	private static readonly Dictionary<string, int> heap = new();
	private static readonly object gate = new();
	private static readonly AutoResetEvent signal = new(false);
	private static readonly SemaphoreSlim semaphore = new(0);
	private static Thread forker;
	private static Thread[] parked;
	private static Timer ticker;
	private static int ticks;
	private static Func<int, int> addOne;
	private static JSObject thing;
	[ThreadStatic] private static int own;

	private abstract class Shape { public abstract int Area(int n); }
	private sealed class Square : Shape { public override int Area(int n) => n * n; }
	private sealed class Oblong : Shape { public override int Area(int n) => n * (n + 1); }

	// hot enough to be compiled, with virtual and delegate calls
	[MethodImpl(MethodImplOptions.NoInlining)]
	private static long Hot(int n)
	{
		Shape a = new Square(), b = new Oblong();
		Func<int, int> f = x => x ^ 5;
		long sum = 0;
		for (int i = 0; i < n; i++)
			sum += ((i & 1) == 0 ? a : b).Area(i & 1023) + f(i);
		return sum;
	}

	private const int HotCount = 3000000;
	private static readonly long hotAnswer = HotPlain(HotCount);

	private static long HotPlain(int n)
	{
		long sum = 0;
		for (int i = 0; i < n; i++)
		{
			int k = i & 1023;
			sum += ((i & 1) == 0 ? k * k : k * (k + 1)) + (i ^ 5);
		}
		return sum;
	}

	private static long HotFor(int ms)
	{
		long sum = 0, turns = 0;
		for (long end = Environment.TickCount64 + ms; Environment.TickCount64 < end; turns++)
			sum += Hot(1000);
		return sum == 0 ? 0 : turns;
	}

	private static bool Ticks()
	{
		int before = ticks;
		Thread.Sleep(100);
		return ticks > before;
	}

	// ---- the parent

	private static void InParent()
	{
		own = 7;
		for (int i = 0; i < 1000; i++)
			heap["k" + i] = i;
		heap["answer"] = 42;
		Check(Hot(HotCount) == hotAnswer, "a hot loop");
		addOne = Js.AddOne();
		thing = Js.Object();
		Check(addOne(1) == 2 && Js.Max(3, 5) == 5, "calls to JavaScript");
		ticker = new Timer(_ => ticks++, null, 5, 5);
		Park();

		int pid = Fork(&Child, 42);
		if (pid <= 0)
			return;
		Check(parked.All(t => t.IsAlive) && addOne(2) == 3 && Ticks(), "the parent goes on as before");
		Messages(pid);
		int code = Wait(pid);
		Check(code == ExitCode, $"the child's exit code is {code}");
		Receive(pid, Unused, 100, out int gone);
		Check(gone < 0 && gone != -ETIMEDOUT && Send(pid, ToChild, [1]) == gone, $"sending to and receiving from a child that has ended: {gone}");

		if (high == null) // three more copies of the heap
		{
			code = Wait(Fork(&Nested, 2));
			Check(code == 3, $"a child of a child of a child: {code}");
		}
		code = Wait(Fork(&Throws, 0));
		Check(code is not 0 and not -1, $"a child that throws exits with {code}");
		RefusedBesideBusy();
		ticker.Dispose();
	}

	private static int Fork(delegate* unmanaged<IntPtr, int> child, int arg)
	{
		var time = Stopwatch.StartNew();
		int pid = mono_wasm_fork(child, arg, 3000);
		Check(pid > 0, $"fork returned {pid} after {time.ElapsedMilliseconds} ms");
		return pid;
	}

	// -1 if it did not end
	private static int Wait(int pid)
	{
		int code;
		return pid > 0 && mono_wasm_fork_wait(pid, &code, 40000) == 0 ? code : -1;
	}

	private static void Park()
	{
		var held = new object();
		parked =
		[
			new(() => { lock (gate) Monitor.Wait(gate); }) { Name = "monitor" },
			new(() => signal.WaitOne()) { Name = "event" },
			new(() => semaphore.Wait()) { Name = "semaphore" },
			new(() => Thread.Sleep(600000)) { Name = "sleeper" },
			new(() => { lock (held) Thread.Sleep(600000); }) { Name = "holder" },
			new(() => { lock (held) { } }) { Name = "contender" },
		];
		foreach (var t in parked)
		{
			t.IsBackground = true;
			t.Start();
		}
		Thread.Sleep(30);
	}

	private static void Messages(int pid)
	{
		var time = Stopwatch.StartNew();
		Send(pid, ToChild, [1, 2, 3]);
		var answer = Receive(pid, ToParent, 60000, out _);
		Check(answer is [2, 2, 3], $"the first answer after {time.ElapsedMilliseconds} ms");

		const int Trips = 500;
		int trips = 0;
		time.Restart();
		for (; trips < Trips; trips++)
		{
			Send(pid, ToChild, [1, 2, 3]);
			if (Receive(pid, ToParent, 5000, out _) == null)
				break;
		}
		Check(trips == Trips, $"{trips} round trips, {time.Elapsed.TotalMicroseconds / Trips:F0} us each");

		var big = new byte[16 << 20];
		new Random(1).NextBytes(big);
		time.Restart();
		Send(pid, ToChild, big);
		answer = Receive(pid, ToParent, 10000, out _);
		long took = time.ElapsedMilliseconds;
		for (int i = 0; i < big.Length; i += 4096)
			big[i]++;
		Check(answer != null && answer.AsSpan().SequenceEqual(big), $"16 MiB there and back in {took} ms");

		Send(pid, ToChild, []); // the last one: both compute for as long now
		long here = HotFor(300);
		answer = Receive(pid, Work, 20000, out _);
		Check(answer != null, $"parent and child compute at once: the child did {(answer == null ? 0 : (double)BitConverter.ToInt64(answer) / here):F2} of the parent's work");
	}

	// The heap is copied while every other thread waits; one that never does makes fork give up, not hang.
	private static void RefusedBesideBusy()
	{
		bool stop = false;
		var busy = new Thread(() => { while (!Volatile.Read(ref stop)) { } });
		busy.Start();
		var time = Stopwatch.StartNew();
		int pid = mono_wasm_fork(&Nested, 0, 200);
		Volatile.Write(ref stop, true);
		busy.Join();
		Check(pid < 0 && time.ElapsedMilliseconds < 2000, $"fork beside a thread that never waits: {pid} after {time.ElapsedMilliseconds} ms");
	}

	// ---- the children

	[UnmanagedCallersOnly]
	private static int Child(IntPtr arg)
	{
		Who = "child: ";
		Failed = 0;
		Check(arg == 42 && heap["answer"] == 42 && heap.Count == 1001, "the heap is there");
		Check(Thread.CurrentThread == forker && own == 7, "it runs as the thread that forked, with its thread statics");
		var alive = parked.Where(t => t.IsAlive).Select(t => t.Name).ToArray();
		Check(alive.Length == 0, $"the parent's other threads are dead here {string.Join(" ", alive)}");
		Check(Hot(HotCount) == hotAnswer, "the hot loop again");
		Caught();
		Waits();
		Check(Task.WaitAll(Enumerable.Range(0, 20).Select(i => Task.Run(async () => await Task.Delay(i))).ToArray(), 5000), "the thread pool and Task.Delay");
		Check(Ticks(), "the parent's timer ticks here too");
		JavaScript();
		Finalizers();
		int wrong = 0;
		Join(Start(6, id => Interlocked.Add(ref wrong, AllocateAndVerify(id, 20000))));
		Check(wrong == 0, "collections under 6 new threads");

		int result;
		while (Receive(Parent, ToChild, 5000, out result) is { Length: > 0 } message)
		{
			for (int i = 0; i < message.Length; i += 4096)
				message[i]++;
			Send(Parent, ToParent, message);
		}
		Check(result == 0, $"messages up to the empty one ({result})");
		Send(Parent, Work, BitConverter.GetBytes(HotFor(300)));
		return Failed == 0 ? ExitCode : 100 + Failed;
	}

	private static void Caught()
	{
		string caught = null;
		try
		{
			try { throw new InvalidOperationException("c"); }
			finally { heap["finally"] = 1; }
		}
		catch (InvalidOperationException e) { caught = e.Message; }
		Check(caught == "c" && heap["finally"] == 1, "exceptions");
	}

	// a thread that is not here waits for each of these
	private static void Waits()
	{
		Action[] waits =
		[
			() => { lock (gate) Monitor.Wait(gate); },
			() => signal.WaitOne(),
			() => semaphore.Wait(),
		];
		int woken = 0;
		var threads = waits.Select(wait => new Thread(() => { wait(); Interlocked.Increment(ref woken); }) { IsBackground = true }).ToArray();
		foreach (var t in threads)
			t.Start();
		Thread.Sleep(20);
		lock (gate)
			Monitor.Pulse(gate);
		signal.Set();
		semaphore.Release();
		Check(threads.All(t => t.Join(2000)), $"a pulse, an event and a semaphore reach the living: {woken} of {waits.Length}");
	}

	private static void JavaScript()
	{
		string threw = null;
		try { addOne(1); }
		catch (JSException e) { threw = e.Message; }
		Check(threw != null && threw.Contains("forked"), $"a function of the parent's page throws: {threw}");
		thing.Dispose();
		Check(Js.Max(3, 5) == 5 && Js.Min(3, 5) == 3, "JavaScript of the child's own, imported before the fork and after it");
	}

	// Not to be inlined into its own native-to-managed wrapper: making the pointer to it that is in its body makes the wrapper, and the
	// interpreter would go round until the stack is full (interp_create_method_pointer).
	[UnmanagedCallersOnly, MethodImpl(MethodImplOptions.NoInlining)]
	private static int Nested(IntPtr depth)
	{
		int code;
		if (depth == 0)
			return 1;
		int pid = mono_wasm_fork(&Nested, depth - 1, 3000);
		return pid > 0 && mono_wasm_fork_wait(pid, &code, 20000) == 0 ? code + 1 : 200;
	}

	[UnmanagedCallersOnly]
	private static int Throws(IntPtr arg) => throw new InvalidOperationException("on purpose");
}
