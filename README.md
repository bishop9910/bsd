# BSD Downloader

一个用 C++20 写的多线程下载器，HTTP/HTTPS 与 BitTorrent（磁力链接、`.torrent` 种子文件）是两个独立引擎，各自编译成一个动态库；CLI 负责按 URL 选择引擎。HTTP 侧支持断点续传、分片下载、哈希校验、全局限速、代理。

项目拆成三部分：

- **`bsd_core`** —— HTTP/HTTPS 引擎，编译为 `bsd_core.dll`（Windows）/ `libbsd_core.so`（Linux、macOS），只暴露 [`include/bsd/bsd_core.h`](include/bsd/bsd_core.h) 里的 `extern "C"` C API。不依赖 libtorrent，单独拿出来就能用。
- **`bsd_bt`** —— BitTorrent 引擎，编译为 `bsd_bt.dll` / `libbsd_bt.so`，只暴露 [`include/bsd/bsd_bt.h`](include/bsd/bsd_bt.h) 里的 C API。不依赖 `bsd_core`，链接 libtorrent，单独拿出来就能用；只有启用 `magnet` feature 时才产出。
- **`bsd`** —— 命令行客户端，用 CLI11 解析参数，同时链接两个 DLL，按 URL 决定把任务交给谁。

两个 DLL 各自持有自己的进度回调、取消入口和日志开关，互不依赖；想让 GUI 同时支持两种协议，就同时带两个 DLL，并在调用方做同样的协议判断（磁力链接 / 本地 `.torrent` → `bsd_bt`，其余 → `bsd_core`）。

## 特性

- **双引擎、双 DLL** —— HTTP 与 BitTorrent 分属 `bsd_core` / `bsd_bt`，可单独发布、单独链接；CLI 同时带两个并负责调度
- **多线程分片下载** —— 按线程数与文件大小自适应切片，多个 worker 并发下载
- **核心 / CLI 分离** —— 核心是动态库 + 纯 C 接口，CLI 只是它的一个调用方，可以另写 GUI
- **断点续传** —— 中断后 `-c` 从上次进度继续，靠 `.meta` + ETag/Last-Modified 校验服务器文件是否变化
- **哈希校验** —— 支持 `md5` / `sha1` / `sha256` / `sha512`，校验失败自动删除
- **重试机制** —— 网络类错误由调用方重试，指数退避
- **全局限速** —— `--limit-rate` 限制所有线程的合计速率，而不是每条连接；BT 引擎用同一参数限制会话总速率
- **自适应分片** —— 分片数与分片大小由线程数和文件大小决定，尽量让所有 worker 都有活干、减少尾部空等
- **代理** —— 支持 HTTP/HTTPS 代理
- **进度回调** —— 每 500ms 回调一次进度，CLI 用它画进度条，GUI 可以直接拿数据
- **静默模式** —— `-s` 关闭所有输出
- **日志文件 / 日志回调** —— 可选写入日志文件，GUI 可注册日志回调
- **自定义请求头** —— `-H` 可重复添加
- **自动文件名** —— 优先 `Content-Disposition`，退回 URL 尾段

## 依赖

- **CMake** >= 3.31
- **C++20** 编译器（MSVC 19.29+ / GCC 10+ / Clang 12+）
- **vcpkg** 管理第三方库

vcpkg 依赖：

- [`libcurl`](https://curl.se/libcurl/) —— HTTP 客户端
- [`OpenSSL`](https://www.openssl.org/) —— 哈希计算
- `fmt` —— 日志格式化（两个引擎都用）
- [`CLI11`](https://github.com/CLIUtils/CLI11) —— 仅 CLI 使用
- `zlib` —— 间接依赖
- [`libtorrent`](https://github.com/arvidn/libtorrent) —— **可选**，只给 `bsd_bt.dll` 用，见 [`vcpkg.json`](vcpkg.json) 里的 `magnet` feature

## 构建

### 1. 设置 vcpkg

```bash
git clone https://github.com/microsoft/vcpkg.git
cd vcpkg
./bootstrap-vcpkg.sh       # Linux / macOS
.\bootstrap-vcpkg.bat      # Windows
```

设置环境变量：

```bash
export VCPKG_ROOT=/path/to/vcpkg    # Linux / macOS
setx VCPKG_ROOT D:\path\to\vcpkg    # Windows
```

### 2. 克隆并构建

```bash
git clone <repo-url> bsd-downloader
cd bsd-downloader

# Windows (MSVC / Visual Studio 2026)
cmake --preset=msvc
cmake --build --preset=msvc

# Linux / macOS (GCC)
cmake --preset=gcc
cmake --build --preset=gcc

# Linux / macOS (Clang)
cmake --preset=clang
cmake --build --preset=clang
```

产物：

- Windows：`build/msvc/src/cli/Release/bsd.exe`、`build/msvc/src/core/Release/bsd_core.dll`，启用 BitTorrent 时还有 `build/msvc/src/bt/Release/bsd_bt.dll`
- Linux / macOS：`build/gcc/src/cli/bsd`、`build/gcc/src/core/libbsd_core.so`，启用 BitTorrent 时还有 `build/gcc/src/bt/libbsd_bt.so`

构建后 CMake 会把两个引擎 DLL 以及它们依赖的 vcpkg 运行时 DLL（libcurl、OpenSSL、fmt、zlib，启用 BitTorrent 时还有 libtorrent 及其依赖）复制到 `bsd.exe` 旁边，所以 `bsd.exe` 可以直接双击 / 命令行运行。

### 3. 启用 BitTorrent 引擎（可选）

`bsd_bt` 依赖 libtorrent，放在 [`vcpkg.json`](vcpkg.json) 的 `magnet` feature 里，默认不安装。要启用：

```bash
cmake --preset=msvc -DVCPKG_MANIFEST_FEATURES=magnet
cmake --build --preset=msvc
```

Linux / macOS 同理，把 preset 换成 `gcc` / `clang`。已经配置过的 build 目录重新执行第一条即可，vcpkg 会补装 libtorrent。

CMake 里对应的开关是 `BSD_ENABLE_BT`（默认 `ON`，只在找得到 libtorrent 时生效）：即使装了 libtorrent，也可以用 `-DBSD_ENABLE_BT=OFF` 跳过 `bsd_bt.dll`。

只想让 CLI 不组合 BitTorrent 引擎、但仍然要 `bsd_bt.dll` 时，用 `-DBSD_CLI_WITH_BT=OFF`：

```bash
cmake --preset=msvc -DBSD_CLI_WITH_BT=OFF
```

这样 `bsd_bt.dll` 照常编译，`bsd.exe` 只链接 `bsd_core.dll`，`-v` 的 `bsd_bt.dll` 行显示 `(not linked into this bsd.exe)`。

没装 libtorrent 时 `bsd_core.dll` 与 CLI 照常构建，只是没有 `bsd_bt.dll`；此时 CLI 对磁力链接 / 种子文件直接报错并以退出码 `5` 结束（编译期没有 `BSD_HAVE_BT`）。

### 4. 单独构建某个 DLL 给 GUI 用

```bash
# 只要 HTTP 引擎
cmake --build --preset=msvc --target bsd_core

# 只要 BitTorrent 引擎（需要先启用 magnet feature）
cmake --build --preset=msvc --target bsd_bt
```

GUI 侧最小用法：

1. HTTP：包含 `include/bsd/bsd_core.h`，链接 `bsd_core.lib`（MSVC）或 `libbsd_core.so` / `libbsd_core.a`，运行时带上 `bsd_core.dll`、libcurl、OpenSSL、fmt 的 DLL；
2. BitTorrent：包含 `include/bsd/bsd_bt.h`，链接 `bsd_bt.lib`，运行时带上 `bsd_bt.dll`、libtorrent 及其 DLL；
3. 两个都带时，调用方按 URL 选择入口（磁力链接 / `.torrent` 走 `bsd_bt_download`，其余走 `bsd_download`）。

## 使用

### 基本用法

```bash
bsd <url> [options]
```

### 示例

```bash
# 下载到当前目录，自动推断文件名
bsd https://example.com/video.mp4

# 指定输出文件名
bsd https://example.com/video.mp4 -o video.mp4

# 下载到指定目录
bsd https://example.com/video.mp4 -d ./downloads

# 16 线程下载
bsd https://example.com/video.mp4 -t 16

# 断点续传
bsd https://example.com/video.mp4 -c

# 全局限速 1MB/s（所有线程合计）
bsd https://example.com/video.mp4 --limit-rate 1M

# 校验 sha256
bsd https://example.com/file.iso \
  --checksum sha256:e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855

# 带自定义请求头
bsd https://example.com/file -H "Cookie: a=1" -H "Referer: https://example.com"

# 走代理
bsd https://example.com/file --proxy http://127.0.0.1:8080

# 静默模式 + 日志文件
bsd https://example.com/file -s --log-file download.log

# 多文件下载
bsd https://example.com/a.zip https://example.com/b.zip -o a.zip b.zip

# 多文件 + 各自校验
bsd https://example.com/a https://example.com/b \
  --checksum sha256:aaa sha256:bbb

# 磁力链接（需要带 bsd_bt.dll 的构建）
bsd "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567"

# 磁力链接：指定保存目录、限制 BT 总速率、10 分钟拿不到元数据就放弃
bsd "magnet:?xt=urn:btih:..." -d ./downloads --limit-rate 4M --bt-metadata-timeout 600

# 磁力链接：固定监听端口、不要 DHT
bsd "magnet:?xt=urn:btih:..." --bt-listen-port 51413 --no-bt-dht

# 本地种子文件（与磁力链接走同一个 BT 引擎，元数据直接从文件读）
bsd ./ubuntu-24.04.torrent -d ./downloads

# 种子文件 + 限定 BT 总速率
bsd ./ubuntu-24.04.torrent -d ./downloads --limit-rate 8M

# BT 走代理（fake-IP 代理下 tracker 被解析成不可路由地址时用这个）
bsd "magnet:?xt=urn:btih:..." --bt-proxy socks5://127.0.0.1:7890
```

## 命令行选项

| 选项 | 说明 | 默认值 |
|---|---|---|
| `url` | 下载 URL（可多个，位置参数），支持 `http(s)://`、`magnet:?xt=...` 与本地 `.torrent` 文件路径 | 必填 |
| `-o, --output` | 输出文件名（可多个，仅 HTTP） | 自动推断 |
| `-d, --dir` | 下载目录 | `.` |
| `-t, --threads` | 每个文件的并发线程数（HTTP） | `16` |
| `-c, --continue` | 断点续传（HTTP） | `false` |
| `--limit-rate` | 进程内所有下载合计限速，如 `1M` / `100K` / `2G`；BT 引擎用它设置会话总速率 | `1G`（约等于不限） |
| `--retry` | 失败重试次数（仅 HTTP） | `3` |
| `--timeout` | 请求超时（秒） | `90` |
| `--proxy` | 代理 URL | 无 |
| `-H, --header` | 自定义请求头，可重复 | 无 |
| `--user-agent` | User-Agent | `bsd-downloader/1.0` |
| `--checksum` | 校验格式 `type:hash`，可重复（仅 HTTP） | 无 |
| `--bt-listen-port` | BT 监听端口，`0` 表示自动挑一个 | `0` |
| `--bt-max-connections` | BT 最大 peer 连接数 | `200` |
| `--no-bt-dht` | 关闭 DHT，只靠 tracker | 开 |
| `--bt-metadata-timeout` | 超过 N 秒拿不到 torrent 元数据就失败，`0` 表示一直等 | `0` |
| `--bt-stall-timeout` | 载荷阶段连续 N 秒无进度且没有已连接的 peer 就失败，`0` 表示只打 WARN 不中止；失败不自动重试，已下数据保留、重跑同一链接续传 | `0` |
| `--bt-save-path` | 种子保存目录，默认跟随 `--dir` | 无 |
| `--bt-proxy` | tracker 与 peer 流量走的代理，如 `socks5://127.0.0.1:7890`、`http://127.0.0.1:8080`，支持 `user:pass@`；设了代理就不再有入站连接 | 直连 |
| `-s, --silent` | 静默模式 | `false` |
| `--log-file` | 日志文件路径 | 无 |
| `-h, --help` | 显示帮助 | — |
| `-v, --version` | 显示 `bsd_core.dll`、`bsd_bt.dll`、`bsd.exe` 三行版本；beta 版额外带各自文件的 SHA-256 | — |

## 工作原理

### 协议调度

调度在 CLI 里做（`src/cli/main.cpp` 的 `is_bt_source()`）：

- URL 以 `magnet:` 开头（大小写不敏感）→ `bsd_bt_download()`，磁力链接；
- URL 是本地已存在、扩展名为 `.torrent` 的普通文件 → `bsd_bt_download()`，种子文件；
- 其余 → `bsd_download()`，HTTP/HTTPS。

两个引擎的进度回调签名一致，CLI 用同一个回调函数；取消语义也一致（`bsd_handle_cancel()` / `bsd_bt_handle_cancel()` 都可在别的线程调用）。`bsd_core` 本身不认识 `magnet:`，把磁力链接交给它只会得到一条 libcurl 的 URL 错误，这是有意的：每个引擎只管自己的协议。

### 分片下载

1. 发 `HEAD` 请求拿响应头，解析 `Content-Length`、`ETag`、`Last-Modified`、`Accept-Ranges`
2. 自适应计算分片：
   - 目标片数 = `threads × 8`；
   - 片大小 = `文件大小 / 目标片数`，再夹到 `[256KB, 16MB]`；
   - 片数上限 4096，最后把文件均分。
   这样大文件有足够多的任务喂满线程池，小文件也不会切得过碎。
3. 每个分片独立发 `Range: bytes=start-end` 请求
4. 每个 worker 用 `seekp(offset)` 写入同一个 `.part` 文件
5. 全部完成 → `rename` `.part` 为最终文件，删 `.meta`

**关键点**：

- 每个 worker 独立打开一个 `ofstream`（`in|out` 模式），避免共享流导致的竞态
- **不用 `app` 模式**，否则 `seekp` 失效
- 所有 worker 结束后才 `rename`，避免文件占用

### 全局限速与源站准入

字节预算和源站准入都放在进程级的 `host_limiter.cpp` 里，HTTP 引擎的所有下载、所有句柄共享同一份状态（BT 引擎仍用自己的会话限速）：

- **字节预算**：所有 worker 共享一条 `RateLimiter` 时间轴，每收到一段数据先为它预约 `bytes / limit_rate` 秒并等待，因此总速率是 `--limit-rate` 而不是“每线程 × limit_rate”。多个句柄设了不同限额时取最小的非零值，`0` 表示不限速且不参与比较；只协调单个进程，多个进程各算各的。
- **每源站并发**：同一个 `scheme+host` 最多 4 个在飞请求（`kDefaultHostConcurrency`）。`dispatch()` 是一个共享队列加固定数量的 runner：只有拿到该源站空位的 runner 才会取走 chunk，等待期间不占着 chunk 睡觉；`HEAD` 也走准入。
- **429/503 冷却**：收到 429/503 后该源站进入冷却，后续请求先等冷却结束。带 `Retry-After` 时按服务器给的秒数（或 HTTP 日期）再加最多 1 秒抖动；不带时按 2s 起、翻倍、封顶 60s 的指数退避并做 ±50% 抖动，避免同批 chunk 同时醒来再次撞墙。`HEAD` 探测最多等 3 秒，超时直接返回可重试错误。
- **429 预算**：每个 chunk 最多收集 5 次 429/503，这些回答不计入普通的 3 次 attempt。某个 chunk 用完预算时只放弃它自己，其他 chunk 继续下完；全部结束后若有人放弃，本次下载返回可重试错误，`.part` 与 `.meta` 保留，带 `-c` 重跑只补差额。只有普通致命错误（3 次 attempt 用完、写盘失败、非 206 等）才会中止其他在飞请求。

### 断点续传

下载中会生成两个文件：

- `{name}.part` —— 数据文件
- `{name}.meta` —— JSON 元数据，记录 URL、ETag、总大小、每个 chunk 的 `done`

续传时：

1. 读 `.meta`，发 `HEAD` 校验：
   - URL 一致
   - 总大小一致
   - ETag 或 Last-Modified 至少一个能对上
2. 校验通过 → 从每个 chunk 的 `begin + done` 继续
3. 校验失败 → 丢弃 `.part` 和 `.meta`，从头下载

**中途崩溃保护**：每下 4MB 自动 flush 数据并保存一次 `.meta`，崩溃后重启能恢复大部分进度。

### 哈希校验

下载完成后计算文件的哈希：

- 与 `--checksum` 提供的值比对
- 不一致 → **删除文件** + 返回不可重试错误
- 一致 → 通过

**注意**：哈希校验失败**不重试**，因为服务器上的文件就是坏的，重试还是同一个。

### BitTorrent（磁力链接 / 种子文件）

`bsd_bt.dll` 只在启用 `magnet` feature 的构建里产出（见 [启用 BitTorrent 引擎](#3-启用-bittorrent-引擎可选)）；没有它时 CLI 直接报错并以退出码 `5` 结束，不做任何网络尝试。

流程：

1. 磁力链接用 `parse_magnet_uri()` 解析；`.torrent` 文件用 `load_torrent_file()` 读出 `add_torrent_params`（文件只读，不会被改写或移动）。两种来源得到同一种参数，`save_path` 取 `bt_save_path`，没设就用 `dir`；
2. 每个下载任务新建一个 `lt::session`（在 `bsd_bt_download()` 的调用线程里），DHT、连接数、监听端口、限速分别来自 `bsd_bt_options`；
3. `add_torrent()` 之后每 200ms `pop_alerts()` 并读 `torrent_.status()`，每 500ms 回调一次进度；
4. 收到 `torrent_finished_alert` 后 `pause()` 停止做种，再等 500ms 让磁盘写完，最后回调一次 `finished=1`。

**和 HTTP 引擎的差异**（调用方需要知道）：

- **元数据阶段**：磁力链接在拿到 torrent 元数据前不知道总大小，此时回调是 `downloaded == 0 && total == 0 && finished == 0`，CLI 显示 `fetching metadata...`；元数据到达后才开始报真实字节数。`.torrent` 文件自带元数据，从第一次回调起就是真实字节数。
- **`output` / `checksum` 被忽略**：一个种子可能是多文件，文件会按种子内部目录结构落在保存路径下，`-o` 没有意义；分片哈希由 BitTorrent 自己校验，不需要 `--checksum`。传了只会打一条警告。
- **不做种**：载荷下完即停，已下载的文件留在磁盘上，不会占用上行带宽。
- **续传靠文件本身**：同一磁力链接 / 种子再次下载时 libtorrent 会校验已有文件、跳过完整分片，等价于断点续传，不产生额外的 `.meta`。
- **元数据可能永远等不到**：没有 peer 时磁力链接会一直挂着，用 `metadata_timeout_seconds`（CLI `--bt-metadata-timeout`）设上限，超时返回不可重试错误。
- **载荷阶段可能一直没进度**：元数据到手后，如果没有已连接的 peer、也没有进度（web seed 配了但一直失败同样算），下载会一直等下去。默认只在这种状态持续 60 秒时打一条 `bt stalled: ...` 的 WARN（只打一次），不中止；需要硬上限时用 `stall_timeout_seconds`（CLI `--bt-stall-timeout`）显式开启。计时从「torrent 曾联系上 swarm」（tracker 回过一次、出现过 peer 或进度）或添加后满 5 分钟才开始，避免冷门种子刚添加就误报（5 分钟兜底分支未纳入自动化用例，验证需要 5 分钟以上的运行）。超时返回的错误**不会自动重试**：已下载数据保留，重跑同一链接即续传。默认关闭是因为 tracker announce 间隔常在 15–30 分钟，冷门种子短时间 0 peer 属正常，默认中止会误杀健康种子。
- **不做自动限速响应**：HTTP 引擎能精确拿到 429 并据此限制源站并发、加冷却；本引擎做不到同样的事——web seed（真正会限流载荷的地方）的 HTTP 状态码不会经 libtorrent alert 暴露出来，tracker 的 429/503 又能拿到、但它和 `connections_limit`、`download_rate_limit` 没有因果关系，降了只会让下载更慢。所以两个引擎在这方面不一致是事实决定的：本引擎只观测（`rate limit hints`、tracker / web seed 错误计数、进度）并依赖 libtorrent 自身的 tracker 与 web seed 退避，唯一的自动停止是上面的停滞检测。`listen_port` / `max_connections` / `limit_rate_bytes_per_second` 仍然完全由调用方决定。
- **不绑定源接口**：监听用通配地址（`0.0.0.0`），源地址交给 libtorrent 自己选。曾试过把 `listen_interfaces` / `outgoing_interfaces` 钉在 IPv4 默认路由所在地址上，那确实能消掉「每个网卡各 announce 一次」的 tracker_error 噪音；但在用 fake-IP 代理（域名被解析成代理的占位地址、真实连接由代理接管）的机器上，钉死源地址会让 libtorrent 对每个 tracker 报 `announce_skipped`（错误码 180），peer 发现退化成只靠 DHT。两害相权，选择保留代理可用性，接受多网卡时多出的 announce 噪音。
- **代理**：`--bt-proxy` 让 tracker 与 peer 连接都走代理，域名由代理解析，从而绕开 fake-IP 代理返回的不可路由占位地址（那会让 libtorrent 对每个 tracker 报 `announce_skipped` / 180）。SOCKS5 会用 UDP ASSOCIATE 承载 UDP tracker（需要代理支持），HTTP 代理只覆盖 TCP。代价是 libtorrent 会把监听套接字换成指向代理的单个套接字，设了代理期间**没有入站连接**，下载仍可用但 peer 会少一些。
- **IPv6 按连通性决定是否监听**：默认只监听 IPv4 通配地址（见上一条）。启动时用一次 500ms 的 TCP 探测（`2606:4700:4700::1111:443`）判断本机是否有可用 IPv6 出口，成功才追加 `[::]`。只用地址存在性判断不可靠：带 Teredo/ISATAP/链路本地地址的主机会被误判为"有 IPv6"，随后每一条 tracker announce 都报 `unreachable`，把观测日志淹掉。探测失败的代价是这一轮只用 IPv4（安全侧）。

## 作为库使用（C API）

### HTTP：`bsd_core.h`

完整定义见 [`include/bsd/bsd_core.h`](include/bsd/bsd_core.h)：

```c
#include <bsd/bsd_core.h>
#include <stdio.h>
#include <stdint.h>

static void on_progress(void* user, uint64_t done, uint64_t total,
                        double speed, int finished) {
  printf("\r%llu/%llu  %5.1f%%  %.1f MB/s",
         (unsigned long long)done, (unsigned long long)total,
         total ? 100.0 * (double)done / (double)total : 0.0,
         speed / 1048576.0);
  if (finished) printf("\n");
}

int main(void) {
  if (bsd_init() != 0) return 1;

  bsd_options opt = {0};
  opt.struct_size = sizeof(opt);
  opt.dir = "downloads";
  opt.threads = 8;
  opt.timeout_seconds = 90;
  opt.limit_rate_bytes_per_second = 4ULL * 1024 * 1024;  /* 4 MiB/s，全局 */

  bsd_handle* handle = bsd_handle_create(&opt);
  if (!handle) {
    fprintf(stderr, "handle: %s\n", bsd_last_error());
    bsd_cleanup();
    return 1;
  }

  bsd_request req = {0};
  req.struct_size = sizeof(req);
  req.url = "https://example.com/big.iso";

  int rc = bsd_download(handle, &req, on_progress, NULL);
  if (rc != BSD_OK) fprintf(stderr, "download failed: %s\n", bsd_last_error());

  bsd_handle_destroy(handle);
  bsd_cleanup();
  return rc == BSD_OK ? 0 : 1;
}
```

要点：

- `bsd_download` 是阻塞调用；GUI 请在单独的工作线程里调用它。
- `bsd_handle_cancel` 线程安全，可从 UI 线程调用；下载会尽快停下并返回 `BSD_ERROR_CANCELLED`。
- 返回码：`BSD_OK` / `BSD_ERROR`（不可重试）/ `BSD_ERROR_RETRYABLE`（可重试）/ `BSD_ERROR_CANCELLED` / `BSD_ERROR_INVALID_ARG`；本线程的错误文本用 `bsd_last_error()` 取。
- 一个 `bsd_handle` 持有一个线程池；在同一个 handle 上串行调用 `bsd_download` 可以复用线程池。
- 日志默认输出到控制台，可用 `bsd_set_log_file` / `bsd_set_log_callback` 接管；`bsd_set_log_silent(1)` 全部关闭。

### BitTorrent：`bsd_bt.h`

完整定义见 [`include/bsd/bsd_bt.h`](include/bsd/bsd_bt.h)：

```c
#include <bsd/bsd_bt.h>
#include <stdio.h>
#include <stdint.h>

static void on_progress(void* user, uint64_t done, uint64_t total,
                        double speed, int finished) {
  if (!finished && total == 0) {
    printf("\rfetching metadata... %.1f MB/s", speed / 1048576.0);
  } else {
    printf("\r%llu/%llu", (unsigned long long)done, (unsigned long long)total);
  }
  if (finished) printf("\n");
}

int main(void) {
  if (bsd_bt_init() != 0) return 1;

  bsd_bt_options opt = {0};
  opt.struct_size = sizeof(opt);
  opt.dir = "downloads";
  opt.save_path = "downloads/torrents";      /* NULL 则用 dir */
  opt.max_connections = 200;
  opt.enable_dht = 1;
  opt.metadata_timeout_seconds = 600;        /* 仅磁力链接，0 = 一直等 */

  bsd_bt_handle* handle = bsd_bt_handle_create(&opt);
  if (!handle) {
    fprintf(stderr, "handle: %s\n", bsd_bt_last_error());
    bsd_bt_cleanup();
    return 1;
  }

  bsd_bt_request req = {0};
  req.struct_size = sizeof(req);
  req.source = "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567";
  req.source_kind = BSD_BT_SOURCE_MAGNET;    /* 本地种子用 TORRENT_FILE，AUTO 也能猜 */

  int rc = bsd_bt_download(handle, &req, on_progress, NULL);
  if (rc != BSD_BT_OK) fprintf(stderr, "torrent failed: %s\n", bsd_bt_last_error());

  bsd_bt_handle_destroy(handle);
  bsd_bt_cleanup();
  return rc == BSD_BT_OK ? 0 : 1;
}
```

要点：

- 进度回调里 `total == 0 && !finished` 表示磁力链接还在获取元数据，GUI 应显示“获取种子信息中”，不要除以 0；种子文件没有这个阶段。
- `output` / `checksum` 不属于这个 API：多文件种子的目录结构会原样建在保存路径下，分片哈希由 BitTorrent 自身校验。
- `BSD_BT_SOURCE_AUTO` 把 `magnet:` 前缀当磁力链接，其余当本地种子文件路径；来源有歧义时显式指定 `BSD_BT_SOURCE_MAGNET` / `BSD_BT_SOURCE_TORRENT_FILE`。
- 返回码：`BSD_BT_OK` / `BSD_BT_ERROR`（不可重试）/ `BSD_BT_ERROR_CANCELLED` / `BSD_BT_ERROR_INVALID_ARG`；错误文本用 `bsd_bt_last_error()` 取。
- 两个 DLL 的结构体都只在末尾追加字段，旧调用方按旧的 `sizeof` 传 `struct_size` 依然可用（未覆盖到的字段走默认值）。

## 项目结构

```
bsd-downloader/
├── CMakeLists.txt
├── CMakePresets.json
├── CMakeUserPresets.json
├── include/
│   ├── bsd/bsd_core.h   # 公开 C API：HTTP 引擎（GUI 只需要这个）
│   ├── bsd/bsd_bt.h     # 公开 C API：BitTorrent 引擎
│   ├── core.hpp
│   ├── curl.hpp         # libcurl 封装
│   ├── download.hpp     # Downloader 类
│   ├── file_name.hpp    # 文件名解析
│   ├── hash.hpp         # 哈希计算
│   ├── json.hpp         # 轻量 JSON
│   ├── log.hpp          # 日志（两个 DLL 共用实现）
│   ├── meta.hpp         # Meta 结构 + 序列化
│   ├── option.hpp       # Options 结构（CLI 解析实现在 src/cli）
│   ├── rate_limiter.hpp # 字节预算
│   ├── host_limiter.hpp # 源站并发与 429 冷却
│   ├── thread_pool.hpp  # 线程池
│   ├── utils.hpp        # 工具函数
│   └── version.hpp      # 版本号（两个 DLL 共用）
└── src/
    ├── bt/
    │   ├── bt_engine.hpp  # BitTorrent 引擎内部接口
    │   ├── bt_engine.cpp  # libtorrent 会话 / 轮询 / 进度
    │   ├── bt_api.cpp     # bsd_bt.h 的 extern "C" 实现
    │   └── CMakeLists.txt
    ├── cli/
    │   ├── main.cpp     # 命令行客户端：两个引擎的调度在这里
    │   ├── option.cpp   # CLI11 参数解析
    │   └── CMakeLists.txt
    ├── core/
    │   ├── c_api.cpp    # bsd_core.h 的 extern "C" 实现
    │   ├── chunk.cpp
    │   ├── curl.cpp
    │   ├── download.cpp
    │   ├── file_name.cpp
    │   ├── hash.cpp
    │   ├── meta.cpp
    │   ├── rate_limiter.cpp
    │   ├── thread_pool.cpp
    │   ├── utils.cpp
    │   └── CMakeLists.txt
    └── res/
        ├── res.rc
        ├── manifest.xml
        └── appIcon.ico
```

## 架构

```
bsd (CLI, CLI11)                         GUI / 其它调用方
   │                                          │
   │ is_bt_source(url)?                       │ 自己判断协议
   ├───────────────┬──────────────────────────┘
   ▼               ▼
bsd_core.dll    bsd_bt.dll               （两个 DLL 互不依赖）
bsd_core.h      bsd_bt.h
   │               │
   ▼               ▼
Downloader      TorrentDownload
HTTP / HTTPS    magnet: / .torrent
libcurl +       libtorrent session
ThreadPool        ├─ parse_magnet_uri()
  ├─ recover()    │  / load_torrent_file()
  ├─ prepare()    ├─ 每 200ms pop_alerts()
  ├─ dispatch()   ├─ 每 500ms 读 status() 报进度
  │   ├─ RateLimiter
  │   └─ 每 4MB flush
  └─ finalize()   └─ finished → pause() 停止做种
```

**线程模型**：

- 每个 `bsd_handle` 一个 `ThreadPool`（`-t` 控制大小）
- 一个进度线程（`bsd_core` 内部，每 500ms 调用一次进度回调）
- 每个分片一个 worker 任务
- `downloaded_bytes` 用 `std::atomic<uint64_t>`
- `meta_` 用 `std::mutex` 保护
- `bsd_bt` 不用线程池：`bsd_bt_download()` 所在的调用线程自己轮询 libtorrent（session 内部另有自己的网络线程）

## 已知限制

- **不支持 HTTP/2**：libcurl 默认 HTTP/1.1
- **不支持多个 URL 并发下载**：CLI 内串行，避免抢带宽
- **限速是客户端节流**：按字节数在写盘前等待，瞬时速度会有小幅波动，长期平均等于 `--limit-rate`
- **取消是协作式的**：正在阻塞的网络读要等本次写回调或超时才退出
- **续传沿用旧的分片计划**：只有新建任务才会按当前线程数重新规划分片
- **`ETag` / `Last-Modified` 都缺失时无法续传**：会从头下载
- **不支持 Cookie 文件**：只能用 `-H "Cookie: ..."` 手动传
- **`bsd_bt.dll` 依赖构建选项**：只有启用 `magnet` feature 才产出；缺失时 CLI 对磁力链接 / 种子文件直接报错并返回退出码 `5`
- **两个引擎不互相回退**：`bsd_core` 收到磁力链接只会报 URL 错误，协议判断在调用方
- **种子文件只读**：`.torrent` 会被读取解析，但不会被改写、移动或删除；不支持边下种子边保存 `.torrent`
- **不做种**：载荷完成即 `pause()`，不会继续上传
- **不能挑种子内的文件**：整包下载，没有文件选择 / 优先级接口
- **BitTorrent 忽略 `-o` 与 `--checksum`**：多文件种子按内部目录结构落盘

## 变更记录

### 0.2.4（2026-12-09）

首个把 HTTP 与 BitTorrent 拆成两个独立 DLL 发布的版本，同时引入 HTTP 侧的源站准入与进程级限速。

- **双引擎拆分为独立 DLL**：`bsd_core.dll` 只做 HTTP/HTTPS，`bsd_bt.dll` 只做 BitTorrent（磁力链接与本地 `.torrent`）；两个 DLL 互不依赖，`bsd.exe` 是唯一组合点，也可以只分发其中一个。
- **HTTP 源站准入**：每个源站最多 4 个分片在飞；429/503 按 `Retry-After`（缺失时 2s 起指数退避，上限 60s，带抖动）冷却，同源站的所有请求共享冷却，冷却期间分片进入延迟队列而不是占住线程；每分片最多 5 次 429/503，耗尽只放弃该分片、其余继续，`.part` 与 `.meta` 保留可续传。
- **进程级限速**：`limit_rate_bytes_per_second` 从「每个下载一份预算」改为进程共享，多个 handle 取最小非零值。
- **BitTorrent**：`--bt-proxy`（socks5 / socks4 / http，支持 `user:pass`）、元数据阶段 WARN、每分钟一行的 `bt status`、停滞检测 `--bt-stall-timeout`。
- **验收**：6.48 GB 的 Ubuntu ISO 经代理下载，SHA256 与官方 `SHA256SUMS` 一致；Ctrl+C 后 `-c` 续传成功；`--limit-rate 2M` 实测约 2 MB/s。

- **修复 `--bt-proxy` 代理端口恒为 `0`**：`proxy_port` 是 int 设置，原先用 `set_str` 写入被 libtorrent 静默丢弃，HTTP tracker 因此报 `10049`、UDP tracker 报 `13`（并非权限或「代理不支持 UDP」）。现在 `apply_settings()` 之后会回读全部设置，任何一项没生效都直接报错，例如 `bt settings rejected by libtorrent: proxy_port=0 (wanted 7897)`。
- **`--no-bt-dht` 从 no-op 变为真正生效**：`enable_dht` 是 bool 设置（默认 `true`），原先用 `set_int` 写入同样被丢弃，DHT 始终开启；2026-12-08 之前所有基于「DHT 已关闭」的观测数据作废。
- **磁力元数据到手后不再触发 `--bt-metadata-timeout`**：计时在元数据 alert 处理后永久解除。
- **alert 日志限流**：单个下载内出现超过 50 种 alert 类型时停止逐类型写 DEBUG，只在汇总里保留计数。
- **新增诊断行**：元数据到手后每 60 秒写一行 INFO，例如 `bt status: peers=2 seeds=1 done=917504/5897308486 rate=22196B/s`，用来区分「没有 peer」和「有 peer 但慢」；进度回调不受影响。
- **新增元数据阶段 WARN**：磁力还在抓元数据、且已经等了 60 秒时，按两种失败分别写一条 WARN（之后每 5 分钟重复一次，只告警不中止）：`no tracker answered yet (N tracker error(s))` 表示 tracker 全都没回（网络/代理/tracker 挂了），`trackers answered but no peer connected` 表示 tracker 回了但没给 peer（冷门 swarm 或失效 infohash）。硬上限仍然只有 `bt_metadata_timeout_seconds`。

## 许可

[MIT](LICENSE)

## 致谢

- [CLI11](https://github.com/CLIUtils/CLI11)
- [libcurl](https://curl.se/libcurl/)
- [OpenSSL](https://www.openssl.org/)
- [libtorrent](https://github.com/arvidn/libtorrent)
- [vcpkg](https://github.com/microsoft/vcpkg)
