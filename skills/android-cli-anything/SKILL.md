---
name: android-cli-anything
description: >-
  Android CLI-Anything (Zygisk v3.5.1) 通用 AI 操控手册：零 Xposed、零无障碍、零 MCP 的 Root
  安卓底层自动化方案。涵盖手机端原生 `cli`、自动微解冻 `@cli_anything_hub`、Linux `/dev/uinput`
  硬件触控、独立浏览器原生 CDP、短信/通知/剪贴板捷径、零注入 `dump`、极速 RAW `cli cap --crop --grid`
  （1:1 光学变焦与 0..1000 游标卡尺），以及可选机载自主子代理（`mobile-agent` + `npu_steplessd`）。
  当需要在已安装 `cli_anything_zygisk` 的 Root 安卓设备上操控、检视或派发任务时使用。
---

# Android CLI-Anything (Zygisk v3.5.1) — AI Agent 通用操控手册

`android-cli-anything-zygisk` 将全部安卓底层自动化能力直接封装在 Root 手机的 `/data/adb/modules/cli_anything_zygisk/` 目录中（`cli`、`mobile-agent`、`npu-start`、`npu-stop` 自动软链至 `/data/adb/ksu/bin/` 或 `/data/adb/cli_anything/`）。全程**无需 Xposed、无需无障碍服务、无需 MCP 服务、无需 `adb forward`**。

---

## 1. 核心能力与双执行模式

本模块提供**两种互补执行模式**，外部 AI Agent 可按任务复杂度与成本灵活分流：

| 执行模式 | 适用范围 | 典型适用场景 | 延迟 / 成本特征 |
| :--- | :--- | :--- | :--- |
| **原生直连 `cli` / `cli batch`** | **全机型通用**（任意 Root ARM64 Android 8.0–17 设备） | 单步原子查询、确定性多步流水线（`cli batch`）、短信验证码/通知/剪贴板、Chrome CDP、`/dev/uinput` 拟真手势、纯像素画布 `--crop --grid` 精点 | 进程内 RPC 仅 `1–5 ms`，无需任何本地模型 |
| **可选机载子代理（`mobile-agent`）** | **可选功能**（需在手机 `/data/adb/cli_anything/npu/` 部署本地 GGUF 模型与 `npu_steplessd`） | 将开放式多步 UI 任务（打开 App 搜索、浏览、读取消息/邮件、切换设置等）整体派发给手机端本地小模型自主循环执行 | 跑在机载 Hexagon HTP NPU（或 CPU）上；宿主机仅需 1 次 ADB 调用，零云端多轮循环 Token |

### 推荐任务路由流程
1. **多步探索型 UI 任务，先探测机载子代理是否可用**：
   ```sh
   adb -s <SERIAL> shell 'su -c "mobile-agent status"'
   ```
   - 若返回 `RUNNING`（或可通过 `npu-start` 拉起）且属于常规多步 UI 操作，可直接用单条 `mobile-agent run "<目标>"` 派给机载子代理自主完成并回收结果摘要。
   - 若设备未部署本地模型、守护未运行、子代理返回 `stuck`，或任务属于 1 步原子查询 / 确定性批处理 / 高危敏感操作 / Chrome CDP 脚本 / 纯画布精点，则直接使用下方的 **原生 `cli`**。
2. **界面感知优先级**：始终优先使用零截图结构化引擎（`cli tree` / `cli sem` / `web-dom` / `cli cdp` / `cli dump`），仅在无控件树的纯像素界面再启用 `cli cap`。

---

## 2. 手机端原生 `cli` 全量指令速查

所有指令均通过本机抽象套接字 `@cli_anything_hub`（`cli_anythingd`）转发；遇到墓碑冻结进程（**cgroup v2**、**cgroup v1 freezer**、**`SIGSTOP`**）时在 `< 1 ms` 内自动微解冻执行并在完成后恢复原冻结态。

### Hub 守护、进程与白名单管理
```sh
cli ping                              # 检查守护进程存活与版本号
cli fg                                # 获取当前前台应用包名
cli sockets                           # 列出当前已注入且在线的 @cli_anything.<pkg> 套接字
cli scope list                        # 查看 Zygisk 注入白名单 (/data/adb/cli_anything/scope.txt)
cli scope add <pkg>                   # 动态加入白名单（免重启手机，重启目标 App 生效）
cli scope remove <pkg>                # 动态移出白名单
cli launch <pkg_or_pkg/.Activity>     # 启动应用（仅包名走 Launcher，含 / 走 am start -n）
```

### 进程内结构化 UI 读取与交互（`0.3 – 8 ms`，0 截图）
大部分指令省略 `<pkg>` 时自动作用于当前前台应用。
```sh
cli status [pkg]                      # 查看目标进程 PID、前台 Activity、窗口数、已挂载引擎与内存
cli tree [pkg] [filter]               # 多窗口原生 View 控件树（自动穿透 Dialog/BottomSheet/Popup）
cli sem [pkg] [filter]                # R8 混淆免疫的 Flutter / Jetpack Compose / WebView 语义树 (@sN)
cli click <pkg> <text>                # 按文字点击（performClick==false 时自动进程内异步触摸兜底）
cli click-id <pkg> <id>               # 按短 resource-id 点击
cli click-desc <pkg> <desc>           # 按 content-description 点击
cli click-ref <pkg> <@vN|@sN>         # 按 tree/sem 返回的精确引用号点击
cli type <pkg> <text> [id]            # 向聚焦或指定 EditText 写入 UTF-8 文本
cli back [pkg]                        # 触发目标应用内返回操作
```

### Linux `/dev/uinput` 硬件触控、系统层与零注入冷兜底
```sh
cli screen                            # 查询亮屏/锁屏状态、分辨率与前台包名
cli wake                              # 熄屏时唤醒屏幕
cli unlock <pin>                      # 亮屏 -> 三次贝塞尔上滑 -> 输入 PIN 解锁并校验
cli dump [filter]                     # 零注入 uiautomator XML 解析冷兜底（输出 @uN、bounds、cx/cy）
cli utap <x> <y> [ms]                 # Linux /dev/uinput 虚拟硬件触屏点击（MotionEvent.flags==0）
cli uswipe <x1> <y1> <x2> <y2> [ms]   # 经由 /dev/uinput 发送三次贝塞尔加减速拟真滑动
cli uclick <pkg> <@vN|text> [ms]      # Zygisk 1 ms 拿精确 bounds -> /dev/uinput 硬件真手指点击
```

### 非 UI 系统捷径（`< 50 ms`）
```sh
cli sms [limit]                       # 读取收件箱最新短信，自动正则提取 4–8 位验证码
cli notify [limit] [filter]           # 结构化读取通知栏列表（{pkg, title, text}）
cli clip                              # 读取系统剪贴板（UTF-8，兼容 Android 8–17）
cli clip set <text>                   # 写入系统剪贴板（UTF-8）
```

### 独立浏览器原生 CDP 桥接（Chrome / Edge / Brave / Chromium）
纯 C++ 零依赖 RFC 6455 WebSocket 客户端，直连本机 `@chrome_devtools_remote` 抽象套接字：
```sh
cli cdp sockets                       # 扫描本机活跃的 *_devtools_remote 套接字
cli cdp list                          # 列出已打开标签页标题、URL 与调试路径
cli cdp dom [tab_idx]                 # 抽取页面可交互 DOM 元素与视口坐标
cli cdp eval "<js>" [tab_idx]         # 在目标标签页执行 JS（默认 awaitPromise=true）
cli cdp nav "<url>" [tab_idx]         # 导航至指定 URL
```

### 极速 RAW 截帧、1:1 局部原图裁剪与坐标标尺
```sh
cli cap [out.bmp] [maxDim=960] [--crop x1,y1,x2,y2] [--grid]
```
- 直接读取未压缩 `screencap` RAW RGBA 流并在内存中输出标准 24-bit bottom-up BMP（`~170–250 ms`，零 PNG/H.264 编码开销）。
- `--crop x1,y1,x2,y2`：直接从原始屏幕缓冲裁切指定矩形区域；未显式传入 `maxDim` 时默认保持 **1:1 原始像素零压缩**。
- `--grid`：叠加 `0..1000` 高对比度坐标网格（`200/400/600/800` 青色实线、`100/300/500/700/900` 黄色虚线，顶部 X 刻度、右侧 Y 刻度，避免遮挡左侧文字）。
- 返回 JSON 含 `srcWidth`、`srcHeight`、`crop:[rx0,ry0,rx1,ry1]`、`width`、`height`、`grid`、`bytes`、`capMs`。

---

## 3. 单次调用流水线（`cli batch`）与原始 JSON RPC（`cli run`）

可将多步操作压缩为**一次手机端本地调用**，通过 stdin（`cli batch -` 或 `cli run -`）传入 UTF-8 JSON：

```json
[
  {"hub": "launch", "target": "com.android.settings/.MainSettings"},
  {"hub": "wait-node", "pkg": "com.android.settings", "filter": "蓝牙", "timeoutMs": 3000},
  {"pkg": "com.android.settings", "cmd": "click", "text": "蓝牙"},
  {"hub": "sleep", "ms": 300},
  {"pkg": "com.android.settings", "cmd": "tree"}
]
```
执行方式：`adb -s <SERIAL> shell 'su -c "cli batch -"' < steps.json`

### 支持的 Hub 编排步骤
- `{"hub":"launch","target":"pkg/.Activity"}`
- `{"hub":"wait-node","pkg":"...","filter":"...","mode":"tree|semantics","timeoutMs":3000}`（每 120 ms 轮询）
- `{"hub":"sleep","ms":400}`
- `{"hub":"tap","x":720,"y":1600}` / `{"hub":"key","code":4}`
- 任意 Hub 指令（`utap`、`uswipe`、`uclick`、`cdp`、`cap`、`sms`、`notify`、`clip`、`screen`、`wake`、`unlock`、`dump`）。

### 完整进程内 JSON RPC 指令集（`cli run`）
除 `status`、`tree`、`semantics`、`click`、`type`、`back` 外，还支持：
- `long-click`、`scroll`、`swipe`（进程内原生手势）
- `web-list`、`web-dom`、`web-eval`、`web-click`、`web-type`（兼容系统 WebView、腾讯 X5、UC WebView，穿透 Shadow DOM 与同源 `iframe`）
- `prefs`（读取应用 `SharedPreferences`）
- `reflect`（对 `activity`、`app`、`@vN` 或类名执行实时 Java 反射，如调用列表 `setSelection` 一步跳转）
- `activity`（获取当前 Activity 详情）。

---

## 4. 纯像素界面游标卡尺精点流程（`--grid` + `--crop` 粗精两步）

当遇到游戏、自绘图标、未加白名单的纯画布界面且无法获取结构化控件树时，采用「粗定位 → 1:1 局部光学变焦 → 真手指点击」流程（云端大模型与机载视觉模型均适用）：

1. **第 1 步 — 带标尺全图粗定位**：
   ```sh
   su -c "cli cap /data/local/tmp/full.bmp 720 --grid"
   ```
   对照图像上的 `0..1000` 标尺读出目标大致中心 `(x1, y1)`，换算为全屏像素 `(cx, cy) = (x1 * srcW / 1000, y1 * srcH / 1000)`。大按钮可直接点击；小字链接或小图标进入第 2 步。
2. **第 2 步 — 1:1 局部原图放大精定位**：
   以 `(cx, cy)` 为中心在 `[0, srcW] × [0, srcH]` 内截取 `480×360` 或 `640×480` 区域 `[rx0, ry0, rx1, ry1]`：
   ```sh
   su -c "cli cap /data/local/tmp/zoom.bmp --crop <rx0>,<ry0>,<rx1>,<ry1> --grid"
   ```
   对照局部 1:1 原图标尺读出精确相对坐标 `(xf, yf)`（`0..1000`），按返回 JSON 的 `crop` 数组还原全屏绝对像素：
   `final_x = rx0 + round(xf * (rx1 - rx0) / 1000)`，`final_y = ry0 + round(yf * (ry1 - ry0) / 1000)`。
3. **第 3 步 — 硬件真手指点击**：
   ```sh
   su -c "cli utap <final_x> <final_y> 45"
   ```

---

## 5. 可选机载子代理（`mobile-agent` + `npu_steplessd`）

在手机 `/data/adb/cli_anything/npu/` 放入本地 GGUF 模型与 `llama.cpp` 动态库后，即可启用零重载、无级动态 FP16 KV 缓存的本地推理守护（`http://127.0.0.1:8080`）与自主操机子代理。

### 手机端目录布局
- 可执行程序：`/data/adb/modules/cli_anything_zygisk/bin/{mobile-agent, npu_steplessd, npu-start, npu-stop}`
- 语言模型权重：`/data/adb/cli_anything/npu/models/qwen35-4b.gguf`（默认 Q4_K_XL）
- 可选视觉投影器：`/data/adb/cli_anything/npu/models/mmproj-qwen35-4b-f16.gguf`（首次收到图片才懒加载，纯文本 0 额外内存）
- 推理运行库：`/data/adb/cli_anything/npu/llama/lib/`（`libllama.so`、`libmtmd.so`、`libggml-*.so` 及可选动态插件 `libggml-vulkan.so`）

### 常用子代理指令
```sh
su -c "mobile-agent status"                                 # 查看守护状态、实时 ctx/KV/RSS 与视觉后端
su -c "npu-start 2048 60"                                   # 启动无级守护（初始 2K ctx，闲置 60s 归零 KV）
su -c "NPU_DEV=none npu-start 2048 60"                      # 非高通骁龙设备切纯 CPU 兜底模式
su -c "NPU_VISION_DEV=CPU npu-start 2048 60"                # 强制视觉编码使用 CPU 后端
su -c 'mobile-agent run "<任务目标>" [--pkg <pkg>] [--max-steps 30]'
su -c "mobile-agent release"                                # 立即释放 KV 缓存至 0 MB（权重继续热驻 NPU）
su -c "mobile-agent stop"                                   # 停止本地守护进程
```

### 本地多模态 HTTP 接口（`127.0.0.1:8080/v1/chat/completions`）
- 兼容 OpenAI 格式 `messages[].content[]`（`{"type":"image_path","path":"/path/to.bmp"}`、`{"type":"image_url","image_url":{"url":"data:image/..."}}`）、顶层 `"images": ["/path/to.bmp"]`，以及 `response_format` 严格 GBNF JSON Schema 约束。
- `GET /health` 与 `GET /props` 返回实时 `n_ctx`、`kv_mb`、`rss_mb`、`vision_available`、`vision_loaded`、`vision_device`。

### 硬件适配与已知边界
- **高通骁龙 Hexagon HTP（`-dev HTP0`）**：建议 16–24 GB 内存（`offload_kqv=false` 将无损 FP16 KV 放于系统内存，支持 `2K..128K` 按 `512 tokens` 无级热切，>64K 自动 `ubatch=256`）。严禁在 Qwen3.5 + HTP0 上开启 `q8_0` KV 量化。
- **视觉后端选择**：`npu-start` 检测到 `libggml-vulkan.so`（可通过 `.github/workflows/build-vulkan-plugin.yml` 按同版本号云编）时自动启用 `Vulkan0`，否则平滑回落 `CPU`。避免使用 `--vision-dev GPUOpenCL`（ViT 算子不全易崩）与 `--vision-dev HTP0`（与语言权重叠加超 ~4 GB FastRPC IOVA 上限）；使用 `Vulkan0` 时建议保持 `image_max_tokens <= 512`（默认 `384`）以避免触发 Android `kgsl` GPU 2 秒单批提交看门狗（`VK_ERROR_DEVICE_LOST`）；若需整屏 2K 原图 `1024+` tokens，可临时切 `NPU_VISION_DEV=CPU`。

---

## 6. 通用运维与免重启热更新

- **Windows 中文传参安全**：避免通过 Windows PowerShell 管道直接向 `adb shell su -c` 传入中文字符（GBK 编码可能导致 `ksud` panic）；建议将 UTF-8 JSON/脚本写入文件后 `adb push` 至 `/data/local/tmp/` 再用 `<` 重定向执行。
- **极速文件检索**：优先查系统 `MediaStore`（`content query --uri content://media/external/file ...`），避免对 `/sdcard` 执行耗时全盘 `find`。
- **免重启热更新**：
  - `engine.dex`：推送新版 DEX 至 `/data/adb/cli_anything/engine.dex`（`0644`），重启目标 App 即刻生效；
  - 原生二进制（`cli_anythingd`、`cli`、`npu_steplessd`）：使用精确进程名 `pkill -x cli_anythingd`（切勿用 `pkill -f`）停止旧进程，替换 `/data/adb/modules/cli_anything_zygisk/bin/` 下文件后重新拉起即可。
- **项目仓库**：https://github.com/UtopiaEcho/android-cli-anything-zygisk
