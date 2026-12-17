# 构建指南

[English](build.md)

Radxa Linkr Debugger 固件的详细构建流程、产物说明和 CI/release asset 参考。

## Zephyr 基线

`west.yml` 固定到 `edc0fe45e251586fb28caba052f9cc74e1615115`
（2026-12-16 查询的 main，4.5.99 开发快照），不使用浮动分支；导入模块也须随该
清单更新。本基线要求 CMake 3.28 以上和 Python 3.12 以上，Nix shell 提供
Zephyr SDK 1.0.1。RP2350 target 以及应用 overlay/conf 文件名改用 `m33_0`；
旧 `m33` 构建目录须经过 pristine 完整重建，不能直接沿用。

## 双 M33 实验构建（AMP）

配置工作区后用 `make firmware AMP=1` 构建双核版，普通 `make firmware` 保持单核。
两者会重建同一目录。直接使用 west 时在 sysbuild 命令末尾加
`-- -DSB_CONFIG_LINKR_AMP=y`。副核镜像嵌入主应用，主核在 Zephyr 的 PCBS
启动器运行前完成复制。MCUboot 和 Flash 分区不变，只使用合成 UF2 或原 OTA 包，
无需单独烧写副核。单核和双核版均在主核启用 LTO 和本地中断表生成以满足镜像预算。

主核独占外设并校验 Sigrok 采样，副核在 5 KiB SRAM 内运行，从 5 KiB 共享区
读取 256–4096 字节的采样副本，计算 RLE 长度。副核启用 minimal libc 和 LTO，
不分配 malloc 堆。估算尚未完成时，主核可并行统计 2–7 路的短游程。
任务忙碌或未及时完成时主核
直接本地计算。此回退仅覆盖任务，不覆盖上游启动握手卡住的情况。

按 [HIL 规范](../testing/hil-functional-test-spec.md) 操作，在多通道 packed 采集前后
用 CDC Shell 执行 `amp`。状态 0/1/2/3 分别表示启动、就绪、处理中、已完成。
使用恒定输入检查 `completed`（完成）、`used`（主核采纳）与 `late`（未及时完成）。
单字节原地编码时，如果前三个采样值不全相同，第一段 RLE 会覆盖尚未读取的数据，
因此直接跳过 RLE 和副核提交。此时计数不增长也要与单核比较解码结果、丢样数和吞吐。
默认启用前还要验证 Flash 写入、OTA 回滚和冷启动。

## Nix 工作流

仓库提供的 `shell.nix` 包含 Zephyr SDK、cmake、ninja、dtc、gperf、pkg-config、
udev、含 Zephyr 包的 Python、Node.js 22、Cargo、rustc、clippy、rustfmt、clang、lld、
wasm-bindgen-cli、Zopfli 1.0.3、固定版本的启用 CH347 的 OpenOCD（`openocd-latest`）、
picotool 和 udisks2。Zephyr SDK 的安装路径由 shell hook 导出，交互式构建
会自动获得 `gdb`、`objdump` 等 SDK 工具。

由于 `shell.nix` 直接使用 nixpkgs 提供的 `cargo` 和 `rustc`，`rustup` 仍是
外部前置；构建前需要安装 `wasm32-unknown-unknown` target。

1. 在仓库根目录进入 shell：

   ```sh
   nix-shell
   ```

2. 更新 west 工作区到清单锁定版本（仅需一次）：

   ```sh
   make workspace
   ```

   该命令在包含本仓库的现有 west 工作区中执行
   `west update --narrow -o=--depth=1`（`west.yml` 位于仓库根）。

3. 构建：

   ```sh
   make firmware
   ```

### 一行式 nix-shell 命令

所有构建步骤也可以不进入交互式 shell，在仓库根目录用单个
`nix-shell --run "..."` 直接执行：

```sh
# 固件（canonical 目录，全量重建）
nix-shell --run "west build -p always -b rpi_pico2/rp2350a/m33_0/mcuboot --sysbuild apps/radxa_linkr_debugger -d build/radxa_linkr_debugger"

# 固件 host-model 单元测试
nix-shell --run "apps/radxa_linkr_debugger/tests/run_unit_tests.sh"

# Rust 主机 CLI（构建 / 测试 / clippy / fmt 检查）
nix-shell --run "cargo build --manifest-path cmd-ng/Cargo.toml"
nix-shell --run "cargo test --manifest-path cmd-ng/Cargo.toml"
nix-shell --run "cargo clippy --manifest-path cmd-ng/Cargo.toml --all-targets -- -D warnings"
nix-shell --run "cargo fmt --manifest-path cmd-ng/Cargo.toml --all --check"

# Web UI 测试与生产构建
nix-shell --run "cd web && npm test"
nix-shell --run "cd web && npm run build"
```

west 工作区（`west init` / `west update`）只需一次性准备，
`make workspace` 可将其刷新到清单锁定版本。

## 本地验证入口

`make check` 是本地可运行的 CI 子集，即使传入 `make -j` 也逐项串行且每项只跑一次：
仓库门禁契约/检查器、持久化配置文档与 loopback 示例、版本同步、CLI fmt/clippy/tests、
Host/Broker/MCP/tray fmt/clippy/locked 全 target tests、原生 decoder fmt/全 feature
clippy/locked 全 target tests、固件 host-model tests、Web tests/production build。
Web build 已生成 WASM decoder，本入口不再单独重复构建一遍 WASM。

发布版 decoder WASM 移除可选的 `name` 段，以减少内嵌 Flash 占用，不改变执行段或 ABI。
浏览器调试栈不再显示内部符号名；源码和原始 Cargo WASM 仍然保留。

定向入口包括 `make gates`、`make persistent-configuration-docs`、
`make version-check`、`make host-fmt host-clippy host-test` 和
`make decoder-fmt decoder-clippy decoder-test`；原有 `cli-*`、`unit-tests`、
`web-test`、`web` 仍可使用。Host 所需 GTK/AppIndicator/udev 原生依赖由项目
Nix shell 提供。
持久化文档入口会先 fetch 锁定的 CLI 依赖；测试自身用 `--locked --offline`
构建并只请求 loopback。直接运行 `node --test` 前需单独准备这些依赖。

`make check` 不运行 firmware sysbuild、Nix 打包、跨平台桌面归档/安装检查或 HIL，
不能替代完整 reusable CI workflow。需要固件时单独运行 `make firmware`，或用
`make all` 先做一次 canonical firmware build 再运行本地子集；`make all` 在 `-j`
下也串行这两个阶段。不要同时启动第二个 firmware build，或对共享产物另起一个
Web generator。HIL 需单独授权并遵循[功能测试规范](../testing/hil-functional-test-spec.md)。

## 内嵌 Web 压缩与资源门禁

固件 Web bundle 以 **Zopfli 1.0.3** 生成的**标准 gzip**嵌入。CMake 查找真实
`zopfli` 可执行文件，并用 `--i30` 调用
`apps/radxa_linkr_debugger/scripts/zopfli_compress.py`；脚本校验 gzip 无
optional header 且 `mtime=0`，解压必须逐字节等于源文件，并检查重复压缩可复现。
`generate_inc_file_for_target` 只对已验证的 gzip 字节做 hex 编码，禁止再次用
别的 codec 压缩。不要给这条内嵌路径增加 Brotli 或其它 content encoding。

Canonical build 保留硬资源门禁：至少 **8 KiB Flash** 和 **32 KiB RAM** 空闲。
ROM/RAM linker assertion 分别要求 `_flash_used <= 0xCBFD8`（843736 字节中保留
8192）和 `_image_ram_size <= 0x7A000`（532480 字节中保留 32768）。超过任一门禁
的 build 必须失败，不能静默吃掉 reserve。`zopfli` 必须存在于 build shell 和
CI；干净固件构建需要 Node.js 22、npm、Rust `wasm32-unknown-unknown` target、
`wasm-bindgen-cli 0.2.121` 和 Zopfli 1.0.3。

## Nix 包边界

flake 对外暴露两个用户级包与一个开发 overlay：

| 包 | 含义 | 单一来源 |
|---|---|---|
| `radxa-linkr-debuggerctl` | 一个 Rust 二进制，外加相对符号链接 `rdb -> radxa-linkr-debuggerctl` | `nix/package.nix`，通过 `nix/overlay.nix` 与 `flake.nix` 导出 |
| `openocd-latest` | 固定版本、启用 CH347 的 OpenOCD 构建（上游 commit `da3920b0a52dc2d394afb222c688dac7e57acc1b`），可执行文件名是 `openocd` | `nix/openocd-latest.nix`，通过 `nix/overlay.nix` 与 `flake.nix` 导出 |
| `overlays.default` | 向 Nixpkgs 导入同时追加上述两个包 | `nix/overlay.nix` |

不存在独立的 `rdb` 派生：CLI 包在主二进制 `radxa-linkr-debuggerctl` 旁安装
一个相对符号链接 `rdb`，两个名字运行的是同一个可执行文件。不要把 `rdb`
拆成独立包，也不要把 `openocd-latest` 改名为 `openocd-ch347` 之类的别名。

`openocd-latest` 包名是稳定的，上游版本被锁定在包含 CH347 支持的 commit
（更新时确定）。它不会在每次求值时浮动；版本更新通过本仓库的 Nix 更新
提交完成。

在仓库内使用固定版本的 OpenOCD 包：

```sh
nix shell .#openocd-latest -c openocd --version
nix shell .#openocd-latest -c openocd -c "adapter list" -c shutdown
```

`adapter list` 必须包含 `ch347`。外部消费者可以使用 flake 引用：

```sh
nix shell github:xzl01/agent-debugboard#openocd-latest -c openocd --version
```

也可以按 flake 输入模型（推荐消费者写法）拉取任一包：

```nix
{
  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    agent-debugboard.url = "github:xzl01/agent-debugboard";
  };

  outputs = { self, nixpkgs, agent-debugboard, ... }:
    let
      system = "x86_64-linux";
      pkgs = import nixpkgs {
        inherit system;
        overlays = [ agent-debugboard.overlays.default ];
      };
    in {
      packages.${system}.default = pkgs.radxa-linkr-debuggerctl;
    };
}
# 之后使用 pkgs.radxa-linkr-debuggerctl 与 pkgs.openocd-latest
```

OpenOCD 工作流与复位注意事项见 `docs/user/openocd.zh-CN.md`。

## 手动工作流（不使用 Nix）

1. 创建 Python 环境并安装 west：

   ```sh
   python3 -m venv .venv
   source .venv/bin/activate
   pip install -U pip west
   ```

2. 初始化 west 工作区：

   ```sh
   west init -l .
   west update --narrow -o=--depth=1
   pip install -r zephyr/scripts/requirements.txt
   pip install -r bootloader/mcuboot/scripts/requirements.txt
   ```

3. 如果还没有安装 Zephyr SDK，需要先安装。当前本地构建已用 Zephyr SDK
   `1.0.1` 验证过。

4. 需要单独安装 Node.js 22、npm、Rust toolchain、`wasm32-unknown-unknown`
   target、`wasm-bindgen-cli 0.2.121` 和 Zopfli 1.0.3 — 这些不包含在 Zephyr requirements
   文件中。

5. 构建：

   ```sh
   source .venv/bin/activate
   make firmware
   ```

## 构建产物

RP2350 sysbuild 的应用产物位于：

```text
build/radxa_linkr_debugger/radxa_linkr_debugger/zephyr/zephyr.signed.bin
build/radxa_linkr_debugger/radxa_linkr_debugger/zephyr/zephyr.signed.hex
```

`zephyr.signed.bin` 是 Zephyr/MCUboot 的格式化文件名。在本项目配置下，它是
**无签名** MCUboot 格式应用二进制，用于 OTA，并非加密签名镜像。release 产物
`radxa-linkr-debugger-rp2350-ota.bin` 即为此文件的副本。

## 固定构建目录策略

始终构建到 `build/radxa_linkr_debugger/`。不要切换到其它 build 目录，也不要使用
临时挂载点里残留的旧 UF2。RP2350 初次安装或恢复刷写 release 发布的合并型
MCUboot 加应用 UF2：`radxa-linkr-debugger-rp2350.uf2`。

## GitHub Actions 产物

`Build` workflow 会检查每次 push 和 pull request。推送 `v*` tag 会触发
`Release` workflow，自动构建固件、打包主机 CLI、创建 GitHub Release，并上传
固定命名的 release assets。

| 产物 | 说明 |
|---|---|
| `radxa-linkr-debugger-rp2350.uf2` | MCUboot + 应用合并固件，用于初次安装、恢复、拖拽刷写或 `picotool` |
| `radxa-linkr-debugger-rp2350-ota.bin` | OTA payload（无签名 MCUboot 格式），来自 sysbuild `zephyr.signed.bin` |
| `radxa-linkr-debugger-rp2350.elf` | 用于调试的 ELF |
| `radxa-linkr-debugger-rp2350.map` | 链接 map |
| `radxa-linkr-debuggerctl-rust_windows_amd64.zip` | Windows x64 Rust CLI/TUI |
| `radxa-linkr-debuggerctl-rust_linux_amd64.tar.gz` | Linux x64 / AMD64 静态链接 Rust CLI/TUI |
| `radxa-linkr-debuggerctl-rust_linux_arm64.tar.gz` | Linux ARM64 / AArch64 静态链接 Rust CLI/TUI |
| `radxa-linkr-debuggerctl-rust_darwin_arm64.tar.gz` | macOS Apple Silicon Rust CLI/TUI |
| `radxa-linkr-desktop_windows_amd64.zip` | Windows x64 统一桌面包：Web UI、Host 网关、Serial Broker、常驻 MCP、CLI、托盘进程与安装脚本 |
| `radxa-linkr-desktop_linux_amd64.tar.gz` | Linux x64 / AMD64 统一桌面包；运行时需要 GTK 3 与 Ayatana AppIndicator 3 |
| `radxa-linkr-desktop_darwin_arm64.tar.gz` | macOS Apple Silicon 统一桌面包 |
| `skills-radxa-linkr-debugger.tar.gz` | Agent skill 打包 |
| `SHA256SUMS.txt` | 所有 release assets 的 SHA256 校验文件 |

每份 CLI 归档都以两个命令名提供同一可执行文件。Unix 归档包含主文件
`radxa-linkr-debuggerctl` 和相对符号链接 `rdb`；Windows 归档包含对应的两个
硬链接 `.exe`。Rust package 仍只有一个 binary target。

正式 Release workflow 固定发布 13 个资产。滚动 nightly 只发布精简的 9 项
canary 资产，不包含桌面包和 Linux ARM64 CLI 压缩包。
