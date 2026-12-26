# CSV plugin example

The preview app can install the standalone CSV package and exercise its two importers and one exporter in either execution mode. The package calls a host service to report row counts, sends progress through callback objects, and reads a localized `max_rows` setting. [Command host](../preview/src/csv_host.cpp) · [Plugin source](plugin/csv_importer.cpp)

## Build the desktop plugin

Build the [example preview](../../README.md#build-the-example-preview) first. From the repository root, build the CSV package with the preview's published SDK and matching toolchain. Enable `CSV_IMPORT_TEST_FIXTURES` to also build the packages used by the regression script.

```sh
cmake -S examples/csv_import/plugin -B build/csv-plugin -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCSV_IMPORT_SDK=<absolute path to preview build>/sdk" -DCSV_IMPORT_TEST_FIXTURES=ON
cmake --build build/csv-plugin
```

## Build and test the bundled desktop plugin

With a shared SDK that includes the testing component, build the host and plugin together from the repository root.

```sh
cmake -S examples/preview -B build/csv-host -G Ninja -DCMAKE_BUILD_TYPE=Release -DHPK_TEST_BUNDLED=ON
cmake --build build/csv-host
ctest --test-dir build/csv-host --output-on-failure
```

The preview stages `example.csv` in the app's plugin directory. The UiTest opens a writable profile, synchronizes the staged directory and calls the importers in-process. It keeps another application declaration alive while exercising a synchronous method and a Task. Enable `CSV_IMPORT_TEST_FIXTURES` in the same build to also run the desktop verifier against the packages under `build/csv-host/packages`.

## Install and call the plugin

Run the preview executable with a profile directory followed by a command. Each command returns one JSON reply. Use a new profile for this example. The `install` command approves `worker_process` execution and the example's `status` host service.

On Windows, run from the repository root in PowerShell.

```powershell
$CsvHost = Join-Path '<preview build directory>' 'example_lib_plugin_kit.exe'
$CsvProfile = 'build/csv-profile'
$CsvPackage = 'build/csv-plugin/packages/csv-importer/Release'

$CsvInfo = & $CsvHost $CsvProfile inspect $CsvPackage | ConvertFrom-Json
& $CsvHost $CsvProfile install $CsvPackage $CsvInfo.digest worker_process status
& $CsvHost $CsvProfile list
& $CsvHost $CsvProfile display example.csv zh-Hans-CN 2
& $CsvHost $CsvProfile import examples/csv_import/sample.csv example.csv
& $CsvHost $CsvProfile settings example.csv zh-Hans-CN
```

On Linux or macOS, set `csv_host` to the [preview executable](../../README.md#build-the-example-preview). On macOS, sign the library before inspection so the approval digest includes the signed bytes.

```sh
csv_host='<path to preview executable>'
csv_profile='build/csv-profile'
csv_package='build/csv-plugin/packages/csv-importer/Release'

if [ "$(uname -s)" = Darwin ]; then
    codesign --force --sign - "$csv_package/plugin.dylib"
fi

digest=$("$csv_host" "$csv_profile" inspect "$csv_package" |
    python3 -c 'import json, sys; print(json.load(sys.stdin)["digest"])')
"$csv_host" "$csv_profile" install "$csv_package" "$digest" worker_process status
"$csv_host" "$csv_profile" list
"$csv_host" "$csv_profile" display example.csv zh-Hans-CN 2
"$csv_host" "$csv_profile" import examples/csv_import/sample.csv example.csv
"$csv_host" "$csv_profile" settings example.csv zh-Hans-CN
```

Use `in_process` in the install command with a separate profile to try native execution. Passing just the profile opens an interactive session. `--cli` opens the same command mode with the default profile. Run `status` in the same session as `import` to see the most recent row count. Use `set-settings <id> <revision> <overrides-file>` with a JSON object such as `{"max_rows": 1}` to limit the next activation to one data row per import.

| Command | Example behavior |
| --- | --- |
| `inspect <package> [locale] [scale]` | Preview the selected directory or bundle payload. The response includes the original resource keys and the resolved `display` for accepted packages. |
| `display <plugin-id> [locale] [scale]` | Resolve the installed name, description and icon even while disabled. The CSV fixture uses SVG and its upgrade uses 1× and 2× PNG files. |
| `round-trip <csv-file> <ssv-file> <plugin-id>` | Parse equivalent delimited inputs, export the table, and reimport the result. |
| `convert <sync\|async> <ssv-file> <output-file> <plugin-id> [chunk-kib]` | Stream a conversion and publish the output after success. |
| `convert-pair <sync\|async> <first-input> <first-output> <second-input> <second-output> <plugin-id>` | Use two inputs and two outputs in one call. The async variant also uses two callback objects. |

## Verify on desktop

Run the Python 3 suite from the repository root with the preview executable and all four fixture directories. On macOS, sign `plugin.dylib` in each directory first.

```sh
python3 examples/csv_import/verify.py "$csv_host" \
    build/csv-plugin/packages/csv-importer/Release \
    build/csv-plugin/packages/csv-faults/Release \
    build/csv-plugin/packages/csv-importer-worker/Release \
    build/csv-plugin/packages/csv-faults-upgrade/Release
```

In PowerShell, use `python` and `$CsvHost`, with the arguments on one line or backticks for line continuation. The suite covers both modes, localized settings, callbacks, streaming inputs and outputs larger than 8 MiB, upgrade recovery, and reopening an existing profile.

Append `--hpk <path-to-hpk>` to exercise `hpk pack`, bundle approval and verification, and bundle upgrades. Keep the HuxerUI CLI and the same SDK available to the verification process. [Desktop verifier](verify.py)

## Verify on Android

Build the [debug preview APK](../../README.md#build-the-example-preview) with the device ABI. From the repository root, build the standalone plugins with the same NDK, ABI, and configuration. This example uses `arm64-v8a`. For an x86_64 device, select `x86_64` in both builds and use its published SDK directory.

```sh
cmake -S examples/csv_import/plugin -B build/csv-android -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="<NDK>/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-23 -DANDROID_STL=c++_shared \
    -DCMAKE_BUILD_TYPE=Debug -DHUXERUI_HOME="<HuxerUI SDK>" \
    -DCSV_IMPORT_SDK="<Android CSV SDK directory>" -DCSV_IMPORT_TEST_FIXTURES=ON
cmake --build build/csv-android
python3 examples/csv_import/verify_android.py \
    examples/preview/platform/android/app/build/outputs/apk/debug/app-debug.apk \
    build/csv-android/packages --serial '<adb-device-id>'
```

The runner installs the debuggable APK, imports independently built packages, and fills all four worker slots before activating another package. It verifies shared-process dispatch, cancellation, package-local disable, worker recovery, upgrades, settings, and large streams in both execution modes. [Android verifier](verify_android.py)
