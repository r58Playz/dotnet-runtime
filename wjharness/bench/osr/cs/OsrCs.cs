// MONO_WASM_JIT_OSR on generic C#: every Run* is a method entered once whose loop runs long enough to transfer
// (interpreter -> JIT). Results are strings so IKVM-side Java can call them by reflection and the host can print them.
using System;
using System.Collections.Generic;

public struct Acc { public long A; public int B; public double C; public object O; }
public struct Pair { public long X; public double Y; }

public static class OsrCs
{
    static long StructLoop (int n)
    {
        Acc acc = default; acc.O = "x";
        for (int i = 0; i < n; i++) {
            acc.A = acc.A * 31 + i; acc.B ^= i; acc.C += 0.5;
            if ((i & 0xFFFF) == 0) acc.O = new int [i & 7];
        }
        return acc.A ^ acc.B ^ BitConverter.DoubleToInt64Bits (acc.C) ^ ((int[]) acc.O).Length;
    }

    static long SpanLoop (int n)
    {
        int[] arr = new int [256];
        Span<int> s = arr;
        long sum = 0;
        for (int i = 0; i < n; i++) { s [i & 255] += i; sum += s [(i * 7) & 255]; }
        return sum;
    }

    static long GenLoop<T> (List<T> list, int reps, Converter<T, long> conv)
    {
        long s = 0;
        for (int r = 0; r < reps; r++)
            for (int i = 0; i < list.Count; i++)
                s = s * 3 + conv (list [i]);
        return s;
    }

    static long ForeachLoop (List<int> list, int reps)
    {
        long s = 0;
        for (int r = 0; r < reps; r++)
            foreach (int v in list) s += v ^ r;
        return s;
    }

    static long RefArrayLoop (int n)
    {
        int[] arr = new int [16];
        for (int i = 0; i < n; i++) { ref int r = ref arr [i & 15]; r += i; }
        long s = 0; for (int i = 0; i < 16; i++) s = s * 7 + arr [i];
        return s;
    }

    static long RefLocalLoop (int n)
    {
        int a = 0, b = 0;
        ref int r = ref a;
        for (int i = 0; i < n; i++) { r += i; if ((i & 1023) == 0) r = ref ((i & 2048) == 0 ? ref a : ref b); }
        return a * 1000003L + b;
    }

    static Pair StructRet (int n)
    {
        Pair p = default;
        for (int i = 0; i < n; i++) { p.X += i ^ (p.X >> 3); p.Y += 1.0 / (i + 1); }
        return p;
    }

    static long DictLoop (int n)
    {
        var d = new Dictionary<int, long> ();
        for (int i = 0; i < n; i++) { int k = i & 1023; d.TryGetValue (k, out long v); d [k] = v * 31 + i; }
        long s = 0; for (int k = 0; k < 1024; k++) s ^= d [k] + k;
        return s;
    }

    static long ThrowLate (int n)
    {
        long s = 0; int[] a = new int [4];
        for (int i = 0; i < n; i++) { s += i; if (i == n - 1) a [i] = 1; }
        return s;
    }

    static int finCount;
    static long ForeachOnly (List<int> l) { long s = 0; foreach (int v in l) s += v ^ (s >> 5); return s; }
    static long UsingLoop (int n)
    {
        long s = 0;
        using (var d = new Disp ()) { for (int i = 0; i < n; i++) s += i ^ d.K; }
        return s * 31 + finCount;
    }
    sealed class Disp : IDisposable { public int K = 3; public void Dispose () => finCount++; }

    public static string Run10 () { var l = new List<int> (); for (int i = 0; i < 20000000; i++) l.Add (i); return ForeachOnly (l).ToString (); }
    public static string Run11 () => UsingLoop (20000000).ToString () + ":" + finCount;

    public static string Run1 () => StructLoop (20000000).ToString ();
    public static string Run2 () => SpanLoop (20000000).ToString ();
    public static string Run3 () { var l = new List<long> (); for (int i = 0; i < 1000; i++) l.Add (i * 17L); return GenLoop (l, 20000, x => x ^ 5).ToString (); }
    public static string Run4 () { var l = new List<int> (); for (int i = 0; i < 1000; i++) l.Add (i); return ForeachLoop (l, 5000).ToString (); }
    public static string Run5 () => RefArrayLoop (20000000).ToString ();
    public static string Run6 () => RefLocalLoop (20000000).ToString ();
    public static string Run7 () { Pair p = StructRet (20000000); return p.X + ":" + BitConverter.DoubleToInt64Bits (p.Y); }
    public static string Run8 () => DictLoop (5000000).ToString ();
    public static string Run9 () { try { return ThrowLate (10000000).ToString (); } catch (IndexOutOfRangeException) { return "caught"; } }
}

public static class OsrMain
{
    public static int Main ()
    {
        Func<string>[] runs = { OsrCs.Run1, OsrCs.Run2, OsrCs.Run3, OsrCs.Run4, OsrCs.Run5, OsrCs.Run6, OsrCs.Run7, OsrCs.Run8, OsrCs.Run9, OsrCs.Run10, OsrCs.Run11 };
        for (int i = 0; i < runs.Length; i++)
            Console.WriteLine ("[osr-cs] Run" + (i + 1) + " = " + runs [i] ());
        return 0;
    }
}
