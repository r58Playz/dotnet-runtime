// Compiled into BenchmarkDotNet's generated wasm project for the multithreaded (ours) arm only, through
// BdnMtShim.targets (passed as CustomAfterMicrosoftCommonTargets). See benchmark-main.mjs.
//
// BDN's main.mjs hands every IPC message from the host to the synchronous [JSExport] JsHost.ReceiveMessage. In a
// multithreaded runtime that call comes from the page thread, which may not call synchronous C# (PreventSynchronous-
// JSExport); and under the modes that allow it, ReceiveMessage completes a TaskCompletionSource whose continuation
// (the benchmark itself) runs inline, calls the synchronous JSImport sendToParent, and gets PNSE because the page
// thread is blocked in the outer call. An async export is dispatched to the managed main thread without blocking the
// page, so the benchmark resumes there and its JSImports reach a free page thread.
using System.Runtime.InteropServices.JavaScript;
using System.Threading.Tasks;

namespace WjBench;

public static partial class BdnMtShim
{
    [JSExport]
    public static Task ReceiveMessageAsync(string message)
    {
        BenchmarkDotNet.Engines.JsHost.ReceiveMessage(message);
        return Task.CompletedTask;
    }
}
