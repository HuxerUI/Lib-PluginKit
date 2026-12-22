# Runtime, Threading, Subscriptions & Cancellation Reference

## Threading Model Matrix

`PluginManager` captures the owning HuxerUI application thread at construction (`TaskScope callbacks`). Runtime behavior adapts cleanly to the calling thread in both `InProcess` and `WorkerProcess`:

| Call Kind | Calling Thread | Behavior (`WorkerProcess` & `InProcess`) |
| --- | --- | --- |
| `Task<T>` method | Host App (UI) thread | Non-blocking `co_await`. Cross-handle concurrent; same-handle serialized unless `HPK_CONCURRENT`. Supports receivers, async streams, and `Task` `HostService` calls. |
| `plugins.SyncWait(task, stop)` | **Background C++ thread** | Posts & launches `task` on the Host App `TaskScope`, blocks background thread, cancels cooperatively on `stop`. |
| `plugins.SyncWait(task, stop)` | Host App (UI) thread | **Fails fast with `ErrorCode::ReentrantCall`** to prevent deadlock. |
| Sync method (ordinary) | Host App (UI) thread | Runs inline; throws `Busy` if handle is occupied; worker `HostService` calls throw `CallbackUnavailable`. |
| Sync method (ordinary) | **Background C++ thread** | Queues cleanly behind active handle calls; `InProcess` marshals to Host App thread; allows sync `HostService` calls in both modes. |
| Sync method (`HPK_CONCURRENT` or `std::stop_token`) | **Background C++ thread** | Runs **truly in parallel** across threads (`WorkerProcess`: Worker thread pool via `RunPluginWorker`; `InProcess`: directly on calling background thread after acquiring handle gate); allows sync `HostService` calls (automatically marshaled to Host App thread) and microsecond cooperative `stop_token` cancellation. |

> Host service implementations (both `Task` and sync) and receiver callbacks **always** run on the host application thread inside `CallbackScope`. They may inspect snapshots (`ListPlugins()`, `ListExtensions()`, `GetSettings()`), but must never reenter PluginKit mutations or extension calls directly (throws `ReentrantCall`).

## Headless `Subscription<T>` Pattern

Use `Task<Subscription<T>>` (or `Task<Subscription<>>` for `void`) when a headless plugin needs to push asynchronous events or call authorized `HostService`s outside any active host RPC.

### Plugin Side
```cpp
Task<Subscription<HandshakeInfo>> MyEngine::Subscribe(
    std::string root, std::shared_ptr<MyClient> client, AsyncInputStream cfg) {
  auto initial = co_await ReadAll(cfg); // Streams & HostServices work during open
  HandshakeInfo info{"my-engine", std::move(root)};

  co_return Subscription<HandshakeInfo>::Create(
      std::move(info), [this, client = std::move(client)](SubscriptionContext ctx) -> std::function<void()> {
        // 1. Optional managed coroutine under subscription scope:
        (void)ctx.Launch([ctx, client]() -> Task<void> {
          auto ws = co_await GetService<MyWorkspace>()->WorkspaceRoot();
          if (client) co_await client->OnReady(ws);
          // Blocking work tied to subscription stop token and teardown drain:
          co_await ctx.RunWorker([](std::stop_token stop) {
            while (!stop.stop_requested()) PollBlocking(stop);
          });
        });

        // 2. Native background thread: MUST use ctx.Post -> ctx.Launch!
        auto bg = std::make_shared<std::jthread>([ctx, client](std::stop_token) {
          while (!ctx.StopToken().stop_requested()) {
            auto ev = NextDiagnostic(ctx.StopToken());
            ctx.Post([ctx, client, ev = std::move(ev)]() mutable {
              if (!client || ctx.StopToken().stop_requested()) return;
              try {
                (void)ctx.Launch([client, ev = std::move(ev)]() -> Task<void> {
                  co_await client->OnDiagnostics(std::move(ev));
                });
              } catch (...) {
              }
            });
          }
        });

        // 3. Teardown hook: runs on plugin App thread when closed by host or ctx.End().
        return [bg] {
          bg->request_stop();
          if (bg->joinable()) bg->join();
        };
      });
}
```

Key `SubscriptionContext` guarantees:
- **Copyable & thread-safe**: `StopToken()`, `Post()`, and `End(std::optional<Error>)` are safe from any thread.
- **Capture-safe `ctx.Launch(Factory&&)`**: Moves the lambda into the outer coroutine frame so lambda captures stay alive until the `Task<void>` finishes.
- **Per-scope backpressure (`HPK_MAX_SCOPE_CALLBACKS = 4`)**: Exceeding 4 concurrent in-flight callbacks on one scope immediately throws `ErrorCode::Busy` without starving sibling subscriptions, mounted views, or RPCs. Coalesce/debounce noisy events on the plugin side.
- **Voluntary completion**: Call `ctx.End()` (clean) or `ctx.End(Error(...))` (failure) from any thread; the host receives it via `sub.OnClosed(std::optional<Error>)`.
- **Clean drain**: Dropping `Subscription`, calling `co_await sub.CloseAsync()`, dropping `ExtensionHandle`, calling `SetEnabled(false)`, or `Shutdown()` revokes grants immediately, triggers `StopToken()`, cancels launched tasks, invokes the teardown hook, and waits for `ctx.RunWorker()` leases before destroying the instance.

## Cooperative Cancellation & Worker Retention

- **Async `Task` plugin code**:
  - Check `auto stop = co_await GetInvocationStopToken();` at safe points.
  - Wrap blocking CPU/I/O work in `co_await RunInvocationWorker([](std::stop_token stop) { ... });` — tracks a background lease so the instance is never destroyed while the job is still exiting.
- **Sync plugin code**:
  - Declare a `std::stop_token stop` parameter on the synchronous extension method and poll `stop.stop_requested()`.
- **Worker grace period**: When the host cancels a `TaskHandle` or triggers a sync `std::stop_token` (or a deadline expires), PluginKit revokes invocation grants immediately, sends a high-priority `Cancel` frame, throws `Cancelled` / `DeadlineExceeded` to the host caller right away, and grants the worker **5 seconds** to unwind.
  - Cooperative unwind within 5s -> **worker PID stays alive** (preserves warm indexes/caches).
  - Unresponsive past 5s -> worker process group is terminated (`Worker::Abort`) and `PluginEventKind::Stopped` is emitted; subsequent handles cleanly spawn a fresh worker.

## `InProcess` vs `WorkerProcess` Parity & Lifecycle Differences

- **Activation & teardown**: `OnActivate(const PluginContext&)` runs once per package generation after full factory/contract validation; instances are destroyed before `OnDeactivate(const PluginContext&)`.
- **Upgrades**:
  - `WorkerProcess`: `UpgradePackage()` stops the old worker, validates all factories in a fresh candidate worker (on a copy of plugin data), and returns `UpgradeStatus::Applied` live.
  - `InProcess`: stages replacement and returns `UpgradeStatus::RestartRequired`; applied on next launch by `ApplyPendingChanges()`.
- **Validation probes**: During `UpgradePackage`, `ValidateFactories` creates and immediately destroys one instance of every factory. **Never start background threads, subscriptions, or side effects in an extension constructor**—start them only inside explicit methods (`Subscribe`, `Open`, etc.).
- **Shutdown**: Always `co_await plugins.Shutdown()` before tearing down the HuxerUI application `TaskScope`.
