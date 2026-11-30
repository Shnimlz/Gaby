# XTaskQueue / XAsync (from microsoft/libHttpClient)

The GDK's task queue and async-block implementation, taken unmodified from
[microsoft/libHttpClient](https://github.com/microsoft/libHttpClient) at commit
`c5007fd9cbdc785518ea6dccc5751b125d451cc1`. **MIT licence** (see `LICENSE`), which is compatible with Gabriela's
GPL-3.0-or-later.

Only what the task queue needs is copied: `Include/XAsync.h`, `Include/XAsyncProvider.h`, `Include/XTaskQueue.h`,
the Win32 sources and headers of `Source/Task/`, and `Source/Common/ResultMacros.h`. The HTTP and WebSocket stack is
not included and nothing here goes online.

libHttpClient's own `pch.h` pulls in that whole stack, so `runtime/shims/xtaskqueue/pch.h` stands in for it with
the few macros and error codes `Source/Task` uses. The Windows build links the sources as `gta6rt_xtaskqueue`
into the runtime and the GDK shim tests. To update the vendored copy, copy the same files from one newer commit,
update the revision above, rebuild `xgameruntime_test` and run the CTest test named `xgameruntime`.
See the [runtime test guide](../../runtime/README.md#tests).
