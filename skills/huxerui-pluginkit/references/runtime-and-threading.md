# Runtime, threading and cancellation

## Package and instance lifetime

The loader validates the entire factory table against registered points before `OnActivate`. Each activation shares one `PluginContext` across all points and instances. A factory can construct an implementation with `const PluginContext&` or use a default constructor. Use `Info()` for identity, `BundleDirectory()` for the read-only installation, `DataDirectory()` for writable data, `Resources()` for package assets and `Settings()` for effective values.

Keep references within that activation. Make data migration in `OnActivate` repeatable. An enabled user upgrade can activate a candidate and construct every factory on copied data before commit. Keep constructors free of externally visible side effects. Start long-lived work explicitly. On orderly teardown the instances are destroyed before `OnDeactivate`. A crash or forced termination can skip teardown. See [host lifecycle](host-and-packages.md) for the different rules for bundled sync and staged upgrades.

## Choose how to call

These scheduling rules apply to managed bindings. An unmarked in-process interface follows ordinary C++ calling, ownership and synchronization rules.

| Caller and operation | Behavior |
| --- | --- |
| Application thread, `Task<T>` | Await the result. Keep both the handle and application scope alive. Move owning arguments into the call. |
| Application thread, synchronous | The caller waits. A conflicting call on that handle reports `Busy`. A worker cannot synchronously call back into the blocked host for a service. |
| Background C++ thread, synchronous | The caller can queue behind conflicting calls. Ordinary in-process calls marshal to the application thread. Concurrent or stop-aware operations can run on background threads. Synchronous host services run on the host application thread. |
| Background C++ thread, `Task<T>` | Use `plugins.SyncWait(task, stop)` or `hpk::SyncWait(app_scope, task, stop)`. Both reject application-thread waits with `ReentrantCall`. Avoid joining a waiting thread from the application thread. |

Distinct handles can progress concurrently. One handle serializes calls by default. Use `HPK_CONCURRENT` only where the implementation safely supports overlap. A `std::stop_token` enables cooperative cancellation independently of that choice. Protect shared state across handles, including package globals.

## Calls back to the host

- **Host service.** The host registers an implementation and grants its contract ID to the package. `hpk::GetService<S>()` is synchronous. Each method resolves the current managed scope and checks its grant. Saving the handle does not extend that scope. Hooks, constructors and independent timers have no service scope.
- **Receiver.** The host passes an object as `std::shared_ptr<R>`. The plugin invokes its Task methods, for example `if (progress) co_await progress->OnRows(rows, bytes);`. The object grants access for that operation or retained scope. No service registration is needed.
- **Task methods.** Await service and receiver calls within the invocation, an awaited child task, a mounted View's `UseTaskScope()` or a subscription's managed coroutine. A raw thread has no such scope.
- **Synchronous services.** Call only inside synchronous managed extension calls. In worker mode the host must initiate the call off its application thread, otherwise the callback reports `CallbackUnavailable`.
- **Reentry.** Service and receiver handlers run on the host application scope. They may inspect `ListPlugins()`, `ListExtensions()` and `GetSettings()`. Schedule mutations or another managed extension call after returning to avoid `ReentrantCall`. A successful host-side write persists even if the outer call fails.

## Streams and cancellation

Move HuxerUI streams into the call. In-process operations use the original endpoints directly. Worker streams proxy reads and writes in chunks up to 1 MiB. Complete one operation per stream before starting another. Synchronous worker stream callbacks use a host I/O thread and must make progress independently of the blocked application thread. Async callbacks run on the host application scope.

Check every I/O result and close every output with `Close()` or `co_await CloseAsync()` before reporting success. Stage files on the host and publish only after successful completion and close. Access ends at invocation completion or retained-scope closure. Cancellation and worker exit revoke outstanding grants.

The default managed call deadline is five seconds, including startup and queue time. Set the call budget when creating handles. A queued timeout leaves active work alone.

- Inspect `co_await hpk::GetInvocationStopToken()` in a Task. Run blocking work through `hpk::RunInvocationWorker` so teardown tracks its lifetime. For synchronous methods accept a `std::stop_token` by value and poll it.
- Cancellation requests cooperative stop. Responsiveness depends on the work checking its token. A worker that unwinds within the five-second cancellation grace period can stay alive. Ignoring cancellation beyond that period retires the worker. In-process code must cooperate to finish teardown.
- An unexpected exit fails pending calls with `WorkerExited`. Release stale handles, inspect diagnostics and acquire a new handle for recovery. Retry side effects only if safe. Android packages sharing a worker process can fail together.

## Mounted UI

Return `View` synchronously by value. Mount it in a bounded host layout and retain the extension handle until unmount. An unmarked in-process View uses the host runtime directly. A worker View opens a separate RemoteRender connection on mount. Its streams, receivers and services use the package's multiplexed PluginKit channel. Launch asynchronous work with `UseTaskScope()` inside the mounted View. Unmounting cancels composition work and revokes grants. Remove the View before disabling or replacing its package.

## Headless subscriptions

Return `Task<hpk::Subscription<T>>` for a continuing session with a handshake value or `Task<hpk::Subscription<>>` without one. Use `Start` for one managed runner. In this example `NextEvent` is a plugin function that waits for a notification or stop and returns an optional event.

```cpp
Task<hpk::Subscription<>> Engine::Watch(std::shared_ptr<Client> client) {
  co_return hpk::Subscription<>::Start(
      [client = std::move(client)](hpk::SubscriptionContext ctx) -> Task<void> {
        while (!ctx.StopToken().stop_requested()) {
          auto event = co_await ctx.RunWorker(NextEvent);
          if (!event || ctx.StopToken().stop_requested()) break;
          if (client) co_await client->OnEvent(std::move(*event));
        }
        ctx.End();
      });
}
```

Use `Create` when setup must register a listener and return a teardown hook. For an external thread, copy the context and post owned event data with `ctx.Post(...)`. In that callback, check `ctx.StopToken()` and call `ctx.Launch(...)` to start a managed coroutine. Limit concurrent reverse callbacks to four per retained scope. Coalesce bursts when needed. Unregister listeners and stop external threads in the hook without waiting for application-thread work. `ctx.RunWorker` leases drain before instance destruction.

The host retains both the extension handle and the move-only subscription. For a typed handshake read `sub.Value()`. Register a callback for plugin-side `ctx.End()` or `ctx.End(error)`.

```cpp
auto sub = co_await engine->Watch(client);
sub.OnClosed([](std::optional<hpk::Error> error) {
  if (error) std::clog << error->what() << '\n';
});
```

Await `sub.CloseAsync()` when teardown must finish before continuing. Dropping the subscription initiates closure. Releasing the extension, disabling the package or shutting down also closes the scope and cancels managed tasks.
