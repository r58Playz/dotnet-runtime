// What the wasm JIT makes of C# that Java code does not have: checked arithmetic, stackalloc, structs by value, addresses of arguments, finally.
// Every case runs Rounds times, so its first rounds are interpreted and the rest compiled. A round's answer must be the first one's, and the
// answers those of .NET on the machine that built this ([conform] lines, build.sh).
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;

public static unsafe class Conform
{
    const int Rounds = 3000;
    const MethodImplOptions NoInline = MethodImplOptions.NoInlining;

    // ---- checked arithmetic
    [MethodImpl (NoInline)] static int AddI (int a, int b) => checked (a + b);
    [MethodImpl (NoInline)] static int SubI (int a, int b) => checked (a - b);
    [MethodImpl (NoInline)] static int MulI (int a, int b) => checked (a * b);
    [MethodImpl (NoInline)] static uint AddU (uint a, uint b) => checked (a + b);
    [MethodImpl (NoInline)] static uint SubU (uint a, uint b) => checked (a - b);
    [MethodImpl (NoInline)] static uint MulU (uint a, uint b) => checked (a * b);
    [MethodImpl (NoInline)] static long AddL (long a, long b) => checked (a + b);
    [MethodImpl (NoInline)] static long SubL (long a, long b) => checked (a - b);
    [MethodImpl (MethodImplOptions.NoInlining)] static long MulL (long a, long b) => checked (a * b);   // still refused (OP_LMUL_OVF), so build.sh does not ask for it
    [MethodImpl (NoInline)] static ulong AddUL (ulong a, ulong b) => checked (a + b);
    [MethodImpl (NoInline)] static ulong SubUL (ulong a, ulong b) => checked (a - b);
    [MethodImpl (MethodImplOptions.NoInlining)] static ulong MulUL (ulong a, ulong b) => checked (a * b);
    [MethodImpl (NoInline)] static int ToI (long a) => checked ((int) a);
    [MethodImpl (NoInline)] static int ToIFromU (ulong a) => checked ((int) a);
    [MethodImpl (NoInline)] static uint ToU (long a) => checked ((uint) a);
    [MethodImpl (NoInline)] static uint ToUFromU (ulong a) => checked ((uint) a);
    [MethodImpl (NoInline)] static long Narrow (long a) => (sbyte) a * 7L + (byte) a * 11L + (short) a * 13L + (ushort) a * 17L + (int) a * 19L + (uint) a * 23L;
    [MethodImpl (NoInline)] static int OwnHandler (int a, int b, int c) { int r = 5; try { r = checked (a + b); r = checked (r * c); } catch (OverflowException) { r ^= 0x55aa; } return r; }

    static readonly long [] Edge = { 0, 1, -1, 2, -2, 7, 127, 128, -128, -129, 255, 256, 32767, 32768, -32768, -32769, 65535, 65536, 46340, 46341, int.MaxValue, int.MinValue,
        (long) int.MaxValue + 1, (long) int.MinValue - 1, uint.MaxValue, (long) uint.MaxValue + 1, 3037000499, 3037000500, long.MaxValue, long.MinValue, long.MaxValue - 1, long.MinValue + 1 };

    static long Try (Func<long> f) { try { return f (); } catch (OverflowException) { return -7777777; } }
    static long Checked ()
    {
        long h = 17;
        foreach (long a in Edge) {
            h = h * 31 + Try (() => ToI (a)); h = h * 31 + Try (() => ToIFromU ((ulong) a)); h = h * 31 + Try (() => ToU (a)); h = h * 31 + Try (() => ToUFromU ((ulong) a)); h = h * 31 + Narrow (a);
            foreach (long b in Edge) {
                h = h * 31 + Try (() => AddI ((int) a, (int) b)); h = h * 31 + Try (() => SubI ((int) a, (int) b)); h = h * 31 + Try (() => MulI ((int) a, (int) b));
                h = h * 31 + Try (() => AddU ((uint) a, (uint) b)); h = h * 31 + Try (() => SubU ((uint) a, (uint) b)); h = h * 31 + Try (() => MulU ((uint) a, (uint) b));
                h = h * 31 + Try (() => AddL (a, b)); h = h * 31 + Try (() => SubL (a, b)); h = h * 31 + Try (() => MulL (a, b));
                h = h * 31 + Try (() => (long) AddUL ((ulong) a, (ulong) b)); h = h * 31 + Try (() => (long) SubUL ((ulong) a, (ulong) b)); h = h * 31 + Try (() => (long) MulUL ((ulong) a, (ulong) b));
                h = h * 31 + OwnHandler ((int) a, (int) b, 3);
            }
        }
        return h;
    }

    // ---- stackalloc: memory below the frame, which calls, collections and a caught exception must leave alone
    [MethodImpl (NoInline)] static int Smash (int depth) { int* p = stackalloc int [16 + depth]; for (int i = 0; i < 16 + depth; i++) p [i] = -1; return depth == 0 ? p [3] : Smash (depth - 1) + p [depth]; }
    [MethodImpl (NoInline)] static void Throw (int n) { int* p = stackalloc int [32]; for (int i = 0; i < 32; i++) p [i] = -2; if (n != 1000000) throw new InvalidOperationException (n.ToString ()); }
    [MethodImpl (NoInline)] static long Sum (Span<int> s) { long t = 0; foreach (int v in s) t = t * 3 + v; return t; }
    [MethodImpl (NoInline)] static long AllocConst (int k) { Span<int> s = stackalloc int [24]; long zero = Sum (s); for (int i = 0; i < s.Length; i++) s [i] = i * k; Smash (5); return zero * 1000003 + Sum (s); }
    [MethodImpl (NoInline)] static long AllocSize (int n, int k) { Span<byte> s = n <= 100 ? stackalloc byte [n] : new byte [n]; long t = 0; foreach (byte b in s) t += b; for (int i = 0; i < n; i++) s [i] = (byte) (i * k); Smash (3); for (int i = 0; i < n; i++) t = t * 5 + s [i]; return t; }
    [MethodImpl (NoInline)] static long AllocLoop (int n) { long t = 0; int* last = null; for (int i = 1; i <= n; i++) { int* p = stackalloc int [i]; for (int j = 0; j < i; j++) p [j] = i * 100 + j; Smash (2); if (last != null) for (int j = 0; j < i - 1; j++) t = t * 3 + last [j]; last = p; } return t; }
    [MethodImpl (NoInline)] static long AllocCatch (int k)
    {
        int* p = stackalloc int [40]; long t = 0;
        for (int i = 0; i < 40; i++) p [i] = i + k;
        try { Throw (k); t = 1; } catch (InvalidOperationException e) { t = e.Message.Length; Smash (4); } finally { Smash (6); t += 10; }
        Smash (7); for (int i = 0; i < 40; i++) t = t * 3 + p [i];
        return t;
    }
    [MethodImpl (NoInline)] static long AllocRefs (string a, object b) { Span<int> s = stackalloc int [9]; s.Fill (3); string c = a + b; if ((c.Length & 7) == 0) GC.Collect (0); Smash (3); return Sum (s) + c.Length + a.Length + b.GetHashCode () * 0; }
    static long Allocs (int r) => AllocConst (7) + AllocSize (1, 3) * 3 + AllocSize (0, 3) * 5 + AllocSize (77, 9) * 7 + AllocSize (300, 9) * 11 + AllocLoop (12) * 13 + AllocCatch (41) * 17 + AllocRefs ("abc", "defgh") * 19;

    // ---- structs by value, made in one block and passed in another
    struct Refs { public string S; public int N; public object O; }
    struct One { public string S; }
    struct Scalar { public long V; }
    [MethodImpl (NoInline)] static long TakeSpans (ReadOnlySpan<char> a, ReadOnlySpan<char> b, ReadOnlySpan<char> c) { long t = 1; foreach (char x in a) t = t * 7 + x; foreach (char x in b) t = t * 11 + x; foreach (char x in c) t = t * 13 + x; return t; }
    [MethodImpl (NoInline)] static long TakeRefs (Refs a, One b, Scalar c, TimeSpan d) { long t = a.S.Length + a.N * 3 + (a.O == null ? 5 : 7) + b.S.Length * 9 + c.V * 11 + d.Ticks; a.S = null; a.N = -1; b.S = null; c.V = 0; return t; }
    [MethodImpl (NoInline)] static long PassOn (Refs a, One b, Scalar c, TimeSpan d, int n) { long t = 0; for (int i = 0; i < n; i++) t = t * 3 + TakeRefs (a, b, c, d); return t; }
    [MethodImpl (NoInline)] static long Spans (string s, int k) => TakeSpans (k > 2 ? s.AsSpan (1, 3) : s.AsSpan (k), "xyz", k > 4 ? s : (k & 1) == 0 ? s.AsSpan ().Slice (2) : default);
    [MethodImpl (NoInline)] static long Loop (ReadOnlySpan<char> s, Scalar c, int n) { long t = c.V; for (int i = 0; i < n; i++) t = t * 5 + s [i % s.Length] + TakeSpans (s.Slice (i % s.Length), s, default); return t; }
    static long Structs ()
    {
        long t = 0;
        for (int k = 0; k < 7; k++) t = t * 31 + Spans ("hello world", k);
        t += PassOn (new Refs { S = "refs" + t, N = 4, O = t > 0 ? "o" : null }, new One { S = "one" }, new Scalar { V = t }, TimeSpan.FromTicks (t & 0xffff), 5);
        return t + Loop ("loop me", new Scalar { V = 3 }, 40);
    }

    // ---- addresses of arguments
    [MethodImpl (NoInline)] static void SetO (ref object o, ref string s, ref int i, ref long l, ref byte b, ref double d) { o = new int [3]; s = s + "!"; i += 5; l *= 3; b += 200; d /= 2; }
    [MethodImpl (NoInline)] static long Args (object o, string s, int i, long l, byte b, double d) { SetO (ref o, ref s, ref i, ref l, ref b, ref d); if ((i & 3) == 0) GC.Collect (0); return ((int []) o).Length + s.Length * 3 + i * 5 + l * 7 + b * 11 + (long) (d * 16); }
    [MethodImpl (NoInline)] static long ArgsCaught (object o, string s, int i) { try { byte b = 1; long l = 2; double d = 3; SetO (ref o, ref s, ref i, ref l, ref b, ref d); Throw (i); } catch (InvalidOperationException e) { s += e.Message; } finally { i++; } return ((int []) o).Length + s.Length * 3 + i * 5; }
    [MethodImpl (NoInline)] static string Swap (ref string a, ref string b) { string t = a; a = b; b = t; return a; }
    [MethodImpl (NoInline)] static string SwapArgs (string a, string b) { Swap (ref a, ref b); return a + b; }
    static long Addresses () => Args ("x", "str", 3, 1L << 40, 100, 9.5) + ArgsCaught (null, "s", 6) * 3 + SwapArgs ("ab", "cde").GetHashCode () * 0 + SwapArgs ("ab", "cde") [0];

    // ---- finally: what was returned stays, in order, however many are left at once
    sealed class Log : IDisposable { public readonly List<int> L; readonly int id; public Log (List<int> l, int id) { L = l; this.id = id; } public void Dispose () => L.Add (id); }
    [MethodImpl (NoInline)] static int KeepsValue (int x) { int r = x; try { return r; } finally { r = 100; Smash (1); } }
    [MethodImpl (NoInline)] static int Merges (int x, List<int> l) { int r; try { if (x == 1) r = 10; else if (x == 2) return 20; else r = x * 3; } finally { l.Add (x); } return r + 1; }
    [MethodImpl (NoInline)] static long Three (int x, List<int> l) { try { try { using (new Log (l, 1)) { if (x == 0) return 5; if (x == 1) goto done; l.Add (x); } } finally { l.Add (2); } l.Add (30); } finally { l.Add (3); } done: l.Add (4); return 6L * x; }
    [MethodImpl (NoInline)] static int LoopOut (int n, List<int> l) { int t = 0; for (int i = 0; i < n; i++) { try { if (i == 2) continue; if (i == 5) break; t += i; } finally { l.Add (i); t *= 2; } } return t; }
    [MethodImpl (NoInline)] static int Rethrows (int x, List<int> l) { try { try { using (new Log (l, 7)) Throw (x); } finally { l.Add (8); } return 1; } catch (InvalidOperationException) { l.Add (9); return 2; } finally { l.Add (10); } }
    [MethodImpl (NoInline)] static string Locks (object o, int x) { lock (o) { lock (l2) { if (x > 0) return "a" + x; } return "b"; } }
    static readonly object l2 = new object ();
    static IEnumerable<int> Iter (List<int> l) { try { for (int i = 0; i < 4; i++) { using (new Log (l, 40 + i)) yield return i; } } finally { l.Add (50); } }
    [MethodImpl (NoInline)] static double Mixed (int x, List<int> l) { double d = x; long q; try { q = x; if (x > 3) return d * 1.5; d += 1; } finally { l.Add (60); } return d + q; }
    static long Finallys ()
    {
        var l = new List<int> (); long t = KeepsValue (9);
        for (int x = 0; x < 5; x++) { t = t * 31 + Merges (x, l); t = t * 31 + Three (x, l); t = t * 31 + LoopOut (x * 2, l); t = t * 31 + Rethrows (x, l); t = t * 31 + Locks (l, x - 1).Length; t = t * 31 + (long) (Mixed (x + 1, l) * 4); }
        foreach (int v in Iter (l)) { t = t * 31 + v; if (v == 2) break; }
        foreach (int v in l) t = t * 31 + v;
        return t;
    }

    static int bad;
    static void Run (string name, int rounds, Func<int, long> f)
    {
        long first = f (0);
        for (int r = 1; r < rounds; r++) {
            long v = f (r);
            if (v != first) { if (bad++ < 20) Console.WriteLine ($"[conform] {name}: round {r} gave {v}, not {first}"); break; }
        }
        Console.WriteLine ($"[conform] {name} = {first}");
    }
    public static int Main ()
    {
        Run ("checked", 60, _ => Checked ());
        Run ("stackalloc", Rounds, Allocs);
        Run ("structs", Rounds, _ => Structs ());
        Run ("addresses", Rounds, _ => Addresses ());
        Run ("finally", Rounds, _ => Finallys ());
        Console.WriteLine (bad == 0 ? "[conform] all rounds agree" : "[conform] FAILED");
        return bad;
    }
}
