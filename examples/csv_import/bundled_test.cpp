#include "csv_contract.host.h"
#include "exporters/export_contract.host.h"

#include <huxerui/pluginkit.h>
#include <huxerui/testing/ui_test.h>

#include <chrono>
#include <iostream>
#include <thread>

namespace {

using namespace huxerui;
using namespace huxerui::pluginkit;
using namespace std::chrono_literals;

Task<void> Verify(File directory, File profile, bool& done, std::exception_ptr& failure) {
  try {
    PluginManager manager(profile, std::nullopt, UseApplicationTaskScope());
    try {
      manager.RegisterExtensionPoint(csv_import::Importers);
      manager.RegisterExtensionPoint(csv_import::Exporters);
      BundledOptions options;
      options.modes = {ExecutionMode::InProcess};
      const auto results = co_await manager.SyncBundledPackages(directory, options);
      if (results.size() != 1 || results.front().plugin_id != "example.csv") {
        throw std::runtime_error("Expected the bundled CSV plugin");
      }
      if (results.front().error) throw std::runtime_error(results.front().message);
      const auto display = co_await manager.GetPackageDisplayInfo("example.csv");
      const auto digest = manager.ListPlugins().front().package.digest;
      const auto removed = co_await manager.RemoveBundledPackage("example.csv", digest);
      if (removed != UninstallStatus::Removed || display.name != "CSV Tools" || !display.icon ||
          !std::get<VectorAsset>(*display.icon).HasValue()) {
        throw std::runtime_error("Expected an owned icon after removing the inactive package");
      }
      co_await manager.SyncBundledPackages(directory, options);
      auto importers = manager.CreateExtensions(csv_import::Importers, "example.csv");
      if (importers.size() != 2 || importers.front()->Delimiter() != ",") {
        throw std::runtime_error("Expected two in-process CSV importers");
      }
      // An empty stream exercises the plugin Task and its timer without granting a host service.
      auto input = AsyncInputStream::FromReader([](std::stop_token, std::size_t) -> Task<IoResult<Bytes>> {
        co_return IoResult<Bytes>(Bytes{});
      });
      const auto result = co_await importers.front()->Import(std::move(input), nullptr);
      if (result.issues.empty()) throw std::runtime_error("Expected an empty CSV diagnostic");
    } catch (...) {
      failure = std::current_exception();
    }
    co_await manager.Shutdown();
  } catch (...) {
    failure = std::current_exception();
  }
  done = true;
}

} // namespace

int main(int argc, char** argv) try {
  if (argc != 3) return 2;
  bool done = false;
  std::exception_ptr failure;
  // Keep two declarations alive so the test cannot pass by finding a unique global Application.
  const Application other([]() -> View { return {}; });
  const Application app([]() -> View { return {}; }, {
      .application_hooks = {[&](ApplicationContext&) {
        (void)UseApplicationTaskScope().Launch(Verify(File(argv[1]), File(argv[2]), done, failure));
      }},
  });
  testing::UiTest ui(app);
  const auto deadline = std::chrono::steady_clock::now() + 20s;
  while (!done && std::chrono::steady_clock::now() < deadline) {
    ui.Pump(1ms);
    std::this_thread::sleep_for(1ms);
  }
  if (!done) throw std::runtime_error("CSV UiTest timed out");
  if (failure) std::rethrow_exception(failure);
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
