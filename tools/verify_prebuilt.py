"""Check the staged host tool before publishing it alongside PluginKit."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile


def verify(executable, target, source, sdk, scratch):
    command = [str(executable)]
    environment = dict(os.environ)
    package_env = {**environment, "HPK_LLVM_ROOT": str(scratch / "missing-llvm")}
    subprocess.run([*command, "--help"], cwd=scratch, env=package_env, check=True)

    package = scratch / "package"
    package.mkdir()
    module = ("plugin.dll" if target.startswith("windows-")
              else "plugin.dylib" if target.startswith("macos-") else "plugin.so")
    (package / module).write_bytes(b"test payload")
    (package / "plugin.json").write_text(json.dumps({
        "schema_version": 1,
        "id": "example.hpk-smoke",
        "version": "1",
        "target": target,
        "execution_modes": ["worker_process"],
        "cpp_abi": "",
        "extensions": [{"point": "example.smoke"}],
    }), encoding="utf-8")
    bundled = scratch / "test.hpk"
    result = subprocess.run([*command, "bundle", str(package), "--output", str(bundled)],
                            cwd=scratch, env=package_env, check=True, stdout=subprocess.PIPE)
    assert target in json.loads(result.stdout)["targets"] and bundled.is_file()

    headers = scratch / "headers"
    headers.mkdir()
    (headers / "contract.h").write_text(
        '#include <huxerui/pluginkit/contract.h>\n'
        'class HPK_REMOTE Smoke { public: virtual ~Smoke() = default; virtual int Value() = 0; };\n',
        encoding="utf-8",
    )
    header_list = scratch / "headers.txt"
    header_list.write_text("contract.h\n", encoding="utf-8")
    options = ["--", "-I" + str(source / "include"), "-I" + str(sdk / "include")]
    generated = scratch / "sdk"
    subprocess.run([*command, "gen", str(headers), str(generated), str(header_list), *options],
                   cwd=scratch, env=environment, check=True)
    [contract] = json.loads((generated / "contract.contract.json").read_text(encoding="utf-8"))
    assert contract["interface"] == "Smoke"
    abi = scratch / "cpp-abi.txt"
    subprocess.run([*command, "abi", str(abi), *options], cwd=scratch, env=environment, check=True)
    assert abi.read_text(encoding="utf-8").strip()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("target")
    args = parser.parse_args()
    binary = "hpk.exe" if args.target.startswith("windows-") else "hpk"
    directory = args.directory.resolve()
    assert len((directory / "hpk.sources").read_text(encoding="utf-8").strip()) == 64
    with tempfile.TemporaryDirectory(prefix="hpk prebuilt ") as temporary:
        verify(directory / binary, args.target, Path(__file__).resolve().parents[1],
               Path(os.environ["HUXERUI_HOME"]).resolve(), Path(temporary))
