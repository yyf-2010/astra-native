# 自动转换服务器资源包

[返回首页](../README.md) · [控制器协议](CONTROL.md) · [合成数据联测](../tests/pack_session.py)

Astra Native 提供可选的 Python 3.9+ 启动器。它和 C++ 客户端共用一个私有缓存目录，依赖 Python 标准库，支持 Linux 和 macOS。以下命令在仓库根目录运行。先按[构建步骤](../README.md#快速构建)编译本次更新的客户端。

## 用合成资源验证

```sh
python3 -IB tests/pack_session.py ./build/astra-idle
python3 -B -m unittest discover -s tests -p 'test_*.py'
```

第一条命令模拟服务器向客户端发送资源包地址与摘要。合成 ZIP 已放入下载缓存，转换缓存为空。客户端验证文件，启动器调用转换器，测试直接读取 RGB565 预览中的快捷栏，检查红色图标被蓝色替换。关闭、重开预览后仍应是蓝色，撤销资源包后应恢复红色。第二次连接检查缓存是否复用。HTTP 下载另由 CTest 的 `pack-transfer` 使用模拟传输测试。

## 首次生成本地基础材质

准备自己有权使用的 Java 版 1.21.11 客户端 JAR 和同版本的注册表报告。报告目录应包含 `blocks.json` 和 `registries.json`，后者需包含物品、村民种类和职业注册表。若单独提供兼容的物品表，可加 `--items /path/to/items.json`。不要将这些文件提交到 Git。

```sh
CACHE="$HOME/.cache/astra-native/774"
python3 -B -m tools.pack_base --root "$CACHE" \
  --jar /path/to/1.21.11.jar --reports /path/to/reports
```

把示例路径换成实际路径。`--root` 必须是尚不存在的新目录。工具只索引需要的视觉文件，以私有权限写入基础数据和材质，生成完成后才发布目录。更换基础数据时请新建一个缓存目录。不要把 JAR、报告、资源包或转换产物放进公开仓库。

## 启动自动模式

```sh
python3 -B -m tools.pack_client --root "$CACHE" --client ./build/astra-idle -- \
  --host 127.0.0.1 --port 25565 --nick LocalReader \
  --allow-http-pack packs.example.invalid:8080
```

示例中的 `packs.example.invalid` 是占位符。将它换成自己信任且有权访问的资源包主机和端口。游戏服务器和资源包来源可以不同。省略 `--allow-http-pack` 将关闭下载。当前下载器接受一个指定的 HTTP 来源，要求对应的 SHA-1 摘要，拒绝不允许的地址及跨来源跳转。明文 HTTP 不提供身份认证或保密性。HTTPS、无摘要或需要额外认证的资源包不在这条下载路径的支持范围内。

- 标准输入和 JSON Lines 输出与普通客户端一致。单独发送一行 `STOP` 结束会话。直接运行启动器不会自动弹出窗口。
- 接入自己的查看器时，父进程显式继承双向套接字，并将 `--video-fd N` 放在 `--` **之前**。查看器按[帧协议](CONTROL.md#按需请求画面)请求画面。启动器负责选择材质，避免从查看器再次发送材质切换指令。手工传入路线描述符的控制器可直接复用 [VisualBank](../controller/pack_bank.py) 和原生 `B` 消息。
- 多个会话可复用同一缓存目录。每个进程独立维护资源包顺序，共用的转换队列通过文件锁串行处理。转换需要至少 384 MiB 剩余磁盘空间。可以设置 `ASTRA_PACK_MEMORY_MAX` 指向可读的 cgroup 内存上限文件，低于 96 MiB 时暂缓启动新转换。此项不限制整个进程的内存。
- 纯 C++ 启动不会调用 Python。自动模式需要源码目录中的 `tools/` 和 `controller/`，单独安装可执行文件不会附带这些模块。

## 数据流与状态

1. C++ 客户端在允许的来源下载资源包或读取已缓存的文件，验证后发布 `PACK_LAYERS`。启动器根据资源包摘要及顺序选择缓存。
2. 转换器读取受限的 ZIP 成员，不执行包内代码。它解析物品模型、部分 CustomModelData 数值和字符串选择、方块、装备、生物变体及支持的动画。字体缓存供外部 HUD 使用。自定义着色器、复杂动态条件和部分模型可能降级或回退。
3. 转换在独立进程运行。完成后原子发布材质目录，客户端在帧之间切换。转换期间保留可用的基础材质或有效的下层资源，撤包后恢复对应层。关闭画面会释放预览资源，已生成的文件保留在磁盘上。

在输出中查找 `type=pack_state`。其中 `layers` 表示请求的层数，`active` 表示当前选择的层数。首次绘制后，`verified=true` 表示原生端已加载预期的覆盖资源组，不能保证每件物品都与 Java 版像素一致。

| 状态 | 含义 |
| --- | --- |
| `base` | 使用本地基础材质 |
| `downloading` | 正在获取或校验资源包 |
| `pending` / `deferred` | 等待转换，或因资源不足暂缓 |
| `ready` / `partial` | 转换已完成，或部分资源被跳过、回退 |
| `unsupported` / `failed` | 来源、摘要或格式不支持，或处理失败 |

`BASE1/` 保存转换用的基础信息，`BANK1/base/` 保存基础材质，`BANK1/<key>/` 保存有序资源包组合的结果。失败记录位于 `BANK1/errors/`。同版本失败记录会阻止重复转换。更换包内容或修复本地环境后，可以用新的私有缓存目录重新初始化。请勿公开缓存和完整会话日志。
