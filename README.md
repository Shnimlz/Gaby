# Gabriela

<p>
  <a href="docs/i18n/README.md">Other languages</a> |
  <a href="#platforms">Platforms</a> |
  <a href="#how-to-build">How to build</a> |
  <a href="#credits">Credits</a> |
  <a href="#license">License</a> |
  <a href="https://discord.gg/TsQG9JVEU6">Discord</a>
</p>

> [!IMPORTANT]
> This repository **does not contain proprietary assets, keys, or executables**, and it does not explain how to obtain
> them. Nothing here decrypts or works around any protection. Everything produced by the build stays local on your
> machine. Never share those files.

## Platforms

| Platform              | Support notes |
| --------------------- | ------------- |
| Windows               | `make_game.py`, `tools/`, and `runtime/` with its tests. |
| Linux                 | Native Python tools and Vulkan tests (`RADV`, `NVIDIA`). `runtime/` cross-compiles with `clang-cl` and `lld-link` and runs under Wine or Proton. |
| macOS (Apple Silicon) | Native Python tools and Vulkan test tools on MoltenVK (Homebrew) or KosmicKrisp; `runtime/` runs under Wine/CrossOver (no geometry stage or `VK_EXT_mesh_shader`). |
| AMD RDNA1 (RX 5000)   | Native 64-wide subgroup execution; see [docs/testing.md](docs/testing.md) for known driver notes. |

How to run tests is documented in [docs/testing.md](docs/testing.md).

## How to build

**Quick start (Windows):**

1. Install the prerequisites below.
2. Clone the repository with its submodule: `git clone --recursive https://github.com/example/example`.
3. Run **`Build.bat`**. Output defaults to `Documents\Gabriela`; an interrupted build resumes from where it stopped.

**Prerequisites:**

- Local input package on disk (`1.0.2.1` manifest layout: `MicrosoftGame.Config` and `.rpf` archives).
- **Windows 10/11 x64**, with about **400 GiB** free for full work files (or ~30 GiB with `--stages check,shaders,runtime`; `--work` and `--out` can point to another drive).
- [Python 3.12+](https://www.python.org/downloads/) on `PATH`.
- [.NET 8 SDK](https://dotnet.microsoft.com/download/dotnet/8.0).
- [Vulkan SDK](https://vulkan.lunarg.com/) (`spirv-as` / `spirv-val`).
- [LLVM 21+](https://github.com/llvm/llvm-project/releases) with the **AMDGPU target** (`llvm-mc`). On Windows, run `scripts\build_llvm_mc.ps1`, install `llvm-tools` from `conda-forge`, or point `LLVM_MC` at WSL `llvm-mc` (see [docs/design.md](docs/design.md#disassembling-shaders)). On Linux, `llvm-mc` on `PATH` is enough.
- Visual Studio 2022 with **Desktop development with C++** and **Windows SDK 10.0.26100+**.
- [ffmpeg](https://ffmpeg.org/download.html) on `PATH` (optional; required for XMA2 decode and `--wav`).

Hardware check:

```powershell
python -I tools/pc_checker.py --cli
python -I tools/pc_checker.py --check --json
```

**CLI usage:**

```powershell
python -I make_game.py --find
python -I make_game.py --pick
python -I make_game.py --check
python -I make_game.py --check --full-check
python -I make_game.py --game "D:\path\to\package" --out "D:\Games\Gabriela" --work "E:\gabriela-work"
python -I make_game.py --stages shaders,assets
python -I make_game.py --game "D:\path\to\package" --wav
python -I make_game.py --wave64-emulate off
```

Optional flags: `--no-float-controls`, `--bary-fallback`, `--texel-offset-fallback`, `--mesh-compute`, `--native-mesh`, `--no-tui`.

### Vulkan diagnostics on Linux

With CMake 3.24+, a C++20 compiler, and Vulkan development headers/loader:

```sh
cmake -S runtime -B runtime/build/linux
cmake --build runtime/build/linux --parallel
./runtime/build/linux/vk_pipeline_check /path/to/spirv
```

### Running the loader on Linux

Cross-compile `runtime/` into `runtime/build/windows` with `clang-cl` and `lld-link` (LLVM 19+) against `xwin` (`XWIN_DIR` or `~/.local/share/xwin-sdk`, see [docs/testing.md](docs/testing.md#the-windows-runtime-on-linux-under-wine-or-proton)), or pass a prebuilt directory via `--runtime-build`:

```sh
python3 -I make_game.py --runtime-build ~/Downloads/runtime-windows
```

Run `<out>/gta6rt.sh --dry-run`, `--init`, or `--run` (with `GABRIELA_LAZY_PSO=1`, `GABRIELA_D3D12=vulkan`, or `GABRIELA_SHADERS`; see [runtime/README.md](runtime/README.md#capture-logs-under-wine)).

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md). Never attach proprietary assets, extracted data, or generated shaders to issues or pull requests.

## Credits

- [rpf9-explorer](https://github.com/breadbbbb/rpf9-explorer) by breadbbbb (`third_party/rpf9-explorer`)
- [Mesa](https://gitlab.freedesktop.org/mesa/mesa) (MIT)
- [libHttpClient](https://github.com/microsoft/libHttpClient) (MIT, `third_party/xtaskqueue`)
- [LLVM](https://llvm.org/)
- [SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools)

## License

GPLv3 (or any later version). See [LICENSE](LICENSE). Third-party code keeps its own license.
