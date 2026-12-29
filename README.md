# Astra Native

面向 Minecraft Java 版 **1.21.11（协议 774）** 的 C++20 无头客户端，支持按需画面预览和自动转换服务器资源包。关闭预览后会话保持在线。一个进程维持一个会话，控制器通过标准输入发送命令，通过标准输出接收 JSON Lines 事件。需要画面时，控制器可以通过本地套接字按帧请求预览。

A headless C++20 client for Minecraft Java Edition 1.21.11. It runs without a JVM or a desktop session. The optional [local browser console](#本地浏览器控制台) supports on-demand preview, keyboard, mouse and chat on loopback. Extra preview cache increases memory use while viewing and defaults to zero. An optional [Python companion](docs/PACKS.md) compiles server resource packs and switches textures between preview frames. Use the [offline smoke test](tests/loopback.py) to exercise the wire protocol and renderer, or see the [controller guide](docs/CONTROL.md) to integrate a frontend.

[快速构建](#快速构建) · [本地控制台](#本地浏览器控制台) · [本地联测](#本地联测) · [服务器资源包](docs/PACKS.md) · [接入控制器](docs/CONTROL.md) · [源码许可](LICENSE) · [第三方说明](THIRD_PARTY_NOTICES.md)

## 这个仓库包含什么

| 模块 | 可以从这里开始读 |
| --- | --- |
| 登录、配置、心跳、世界切换、服务器弹窗 | [会话](vendor/native-client/src/live_client.cpp) · [协议编解码](vendor/native-client/src/live_wire.cpp) |
| 区块缓存、碰撞、移动、物品栏与交易 | [世界](vendor/native-client/src/world.cpp) · [玩家](vendor/native-client/src/player.cpp) · [物品栏](vendor/native-client/src/inventory.cpp) |
| 软件渲染、实体、按需预览和界面数据 | [渲染器](vendor/native-client/src/renderer.cpp) · [实体](vendor/native-client/src/entities.cpp) · [菜单文字](client/menu_labels.hpp) |
| 服务器资源包自动转换、叠加和缓存 | [启动器](tools/pack_client.py) · [转换器](tools/pack_compile.py) · [缓存选择](controller/pack_bank.py) |
| 控制命令、服务器信息、玩家列表、路线逻辑 | [进程入口](client/main.cpp) · [记分板](client/scoreboard.hpp) · [玩家列表](client/player_roster.hpp) · [示例场景](client/route_profile.hpp) |

原生核心沿用作者 ESP32-P4 项目的代码和目录布局，普通构建所需的源码都在仓库内。无需开发板、ESP-IDF、Java 或游戏安装目录。可选的对照构建见[核心说明](vendor/native-client/SOURCE.md)。

本仓库包含原生客户端、可选的本机网页控制台和 Python 资源包工具。多账号调度和断线重启策略由外部程序负责。仓库不含账号、线上配置、真实路线、游戏文件、皮肤或服务器资源包。示例坐标和菜单适用于离线测试，登录时不会自动执行路线。

## 快速构建

使用支持 C++20 的编译器及标准库、CMake 3.16 以上版本、OpenSSL 的 libcrypto、zlib 和 POSIX 线程。Python 3.9 及以上版本用于可选的本机控制台、进程联测和资源包转换。

在较新的 Debian 或 Ubuntu 上可以安装以下依赖。

```sh
sudo apt install git build-essential clang cmake libssl-dev zlib1g-dev python3
export CXX=clang++
```

在装有 Apple 命令行工具和 Homebrew 的 macOS 上可以使用以下命令。

```sh
brew install cmake openssl@3
export OPENSSL_ROOT_DIR="$(brew --prefix openssl@3)"
```

两个平台使用相同的构建步骤。

```sh
git clone https://github.com/yyf-2010/astra-native.git
cd astra-native
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 4
(cd build && ctest --output-on-failure)
./build/astra-idle --help
```

## 本地浏览器控制台

先完成构建。以下示例连接自己管理、允许离线模式的本机测试服。没有测试服时可直接运行下一节的回环测试。

```sh
python3 -IB tools/local_console.py --client ./build/astra-idle --host 127.0.0.1 --port 25565 --nick LocalReader
```

1. 用同一台电脑的浏览器打开终端打印的地址，默认是 `http://127.0.0.1:8767/`。端口占用时加 `--listen 0` 自动选择。控制台只监听 IPv4 回环地址，请勿反向代理或转发端口。
2. 区块就绪后点击「开启预览」。点击画面锁定鼠标，Esc 释放，WASD 移动，R 开关物品栏，F5 切换视角。支持修改键位、Shift 点击快速移动、发送聊天和斜杠命令。
3. 可选择 240×180、480×360、960×720 和 20、30、60 FPS 目标。计数器统计浏览器绘制的帧数，静止时也可能包含重复画面。世界、背包和状态栏由本机 C++ 绘制，浏览器显示帧并处理输入。Python 标准库负责本机通信。
4. 停止预览或隐藏标签页会停取画面。终端进程仍维持会话。再次查看时重新开启预览，结束整个客户端请在终端按 Ctrl+C。

生存模式中，每颗爱心或鸡腿代表 2 点，半个代表 1 点。鸡腿外的金圈从右向左显示饱和度，每圈 2 点。数值来自服务器，未收到更新时不画金圈。服务器若只同步是否耗尽，客户端也只能显示最近收到的值。

### 可选性能设置

| 控制台启动参数 | 原生客户端参数 | 作用 |
| --- | --- | --- |
| `--cache low`（默认） | `--preview-cache-mib 0` | 保留基础表面缓存，不申请扩展内存。 |
| `--cache performance` | `--preview-cache-mib 4` | **预览期间每个进程最多额外占用 4 MiB 缓存**，停止预览后释放。 |
| `--cache N` | `--preview-cache-mib N` | N 为 1 至 16 的整数，单位 MiB。此预算只限制扩展缓存，进程还需要世界、网络、实体和帧缓冲内存。 |
| `--adaptive-chunks` | `--adaptive-chunks` | 依据处理耗时、锁等待和世界内存预算，在每刻 1 至 4 个区块之间调整请求。默认固定为 2。开启后可能增加瞬时网络流量。 |

扩展缓存适合反复经过相同区块的场景，无法保证所有场景都变快。卸载后只保留有限的表面数据和用于比对的方块副本。重新收到有效区块且坐标与方块内容完全匹配时才能复用，并检查邻接区段。光照与生物群系以当前数据为准。资源包切换时失效。分配失败时自动退回基础缓存。

需要资源包时按[转换说明](docs/PACKS.md)初始化，再为控制台加 `--pack-root` 和缓存目录。可选的浏览器联测需要 Node.js、Playwright 和对应浏览器，运行 `python3 -IB tests/console_browser.py ./build/astra-idle`。默认 Chromium，可用环境变量 `CHROME` 指定可执行文件，或设 `ASTRA_WEBKIT=1` 使用 WebKit。联测自带模拟服。

## 本地联测

不需要真实账号或游戏服务器。下面的脚本在回环地址上临时启动模拟服务，检查登录、心跳、收到区块后的首帧、关闭预览、转服限制和退出原因。CMake 找到合适的 Python 时会把这项检查加入 CTest。

```sh
python3 -IB tests/loopback.py ./build/astra-idle
```

要连接自己管理且允许离线模式客户端的测试服，可以运行以下命令。

```sh
./build/astra-idle --host 127.0.0.1 --port 25565 --nick LocalReader
```

保持标准输入打开，单独输入一行 `STOP` 可结束会话。程序没有 Microsoft 账号认证流程。遇到要求在线认证的服务器会以 `online-account-required` 结束。请遵守所在服务器的规则。

## 服务器资源包

[按步骤启用自动转换](docs/PACKS.md)。首次使用时从自己的 1.21.11 客户端和注册表生成基础材质。之后启动器会处理允许来源的新资源包，按服务器指定顺序叠加，复用已转换的缓存，并在下一次预览时切换。普通 C++ 启动方式仍可单独使用。

无需游戏文件即可运行下面的测试。它模拟服务器发包，检查快捷栏像素、关闭再打开预览、撤包恢复和第二次连接复用缓存。

```sh
python3 -IB tests/pack_session.py ./build/astra-idle
```

## 构建和运行选项

| 选项 | 用途 |
| --- | --- |
| `-DASTRA_RENDER_SCALE=1`、`2`、`4` | 设置可请求的最高预览分辨率，分别为 240×180、480×360 和 960×720。默认值为 4。 |
| `-DBUILD_TESTING=OFF` | 仅构建客户端和依赖库。 |
| `-DASTRA_SANITIZE=ON` | 在支持的编译器上启用 AddressSanitizer 和 UndefinedBehaviorSanitizer。建议另建 Debug 构建目录。 |
| `--world-memory-mib N` | 地形缓存预算为 2 至 20 MiB，默认 6 MiB。进程总内存还包括网络、实体和预览等开销。 |
| `--world-radius N` | 保留的区块半径为 1 至 12，默认 4。 |
| `--video-fd N` | 使用父进程传入的双向套接字。没有画面请求时无需持续出帧。 |

转服和 HTTP 资源包下载默认关闭。缓存目录、接入权限、命令和二进制帧格式见[控制器接入说明](docs/CONTROL.md)。

## 许可

本项目的原创部分以 **[MIT + NO CLAUDE（MITNC-1.0）](LICENSE)** 公开源码，标识为 `LicenseRef-MITNC-1.0`。该许可对 Anthropic 及条文定义的相关主体设有限制。独立用户为自身非 Anthropic 目的使用工具的条款见第 2(c) 节。请按[许可全文](LICENSE)和[第三方说明](THIRD_PARTY_NOTICES.md)判断使用范围。

这是独立的非官方项目，与 Mojang 或 Microsoft 没有关联，未获其背书。
