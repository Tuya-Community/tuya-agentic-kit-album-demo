# PC 相册 Demo —— 工程结构与编译指南

> 适用读者：具备 Linux 开发经验（熟悉 shell、cmake、gcc）的集成/开发人员。
> **本文是相册功能的主文档（总览入口）**：§1 功能与工程总览，§2~§3 工程结构，
> §4~§5 编译与运行，§6~§7 常见问题与二次开发。
> 各功能的详细行为（DP 点表、fileStorageDl 推送协议、云相册、失败语义）见
> 《[相册功能说明.md](相册功能说明.md)》；嵌入式移植见
> 《[相册芯片端移植事项说明.md](相册芯片端移植事项说明.md)》。
> 基线：Agentic_kit 仓库当前 master（相册增量已合入，含 `modules/album-client` 与
> `examples/posix/album`）。

---

## 1. 功能与工程总览

### 1.1 功能概述

本工程实现一个 **PC（POSIX/Linux）上的"云相框"设备端程序**：App 把照片推到云端，
设备自动下载解密、本地保存，按可配置间隔轮播；控制与状态全部经数据点（DP）完成，
照片本体走对象存储大流量通道（详见《[相册功能说明.md](相册功能说明.md)》§2）。

| 功能 | 一句话说明 |
|---|---|
| 照片接收 | App 推送 jpg（≤2MB，相册容量 300 张，超限自动淘汰最旧） |
| 轮播 | 开关（DP 21）+ 间隔 3~86400 秒（DP 22，默认 10s） |
| 点播 | 指定某张照片立即播放（DP 32，一次性指令） |
| 云相册播放集 | 只轮播所选云相册清单内的本地照片（DP 102） |
| 屏幕控制 | 屏幕开关、亮度、定时开关屏计划（DP 101） |
| 删除同步 | App 删 / 设备删 / 容量淘汰，两端清单保持一致 |
| 状态上报 | 面板随时下发协议 31 即得全量状态 |
| Web 查看器 | 本机 8080 浏览器界面（演示/调试） |

各功能的 DP 点表与上报时机、fileStorageDl 协议交互、文件加密格式与校验、
失败与重试语义、App 推送约束等细节，**统一见《[相册功能说明.md](相册功能说明.md)》**。

> 相关文档：《[相册功能说明.md](相册功能说明.md)》（功能细节）、
> 《[相册芯片端移植事项说明.md](相册芯片端移植事项说明.md)》（嵌入式移植事项清单）。

### 1.2 工程定位

本工程同时是**相册协议模块在真实 Linux 环境下的参考实现**——协议层
（`modules/album-client`）平台无关，可平移到嵌入式目标；应用层（demo）演示怎么接线。

## 2. 仓库布局（只列与相册相关的部分）

```
agentic_kit/
├── modules/
│   ├── iot-client/            # MQTT 接入、DP 层、ATOP 泛化调用（album 的前置依赖）
│   └── album-client/          # ★ 相册协议模块（平台无关，纯协议）
│       ├── include/album_client.h     # 公共 API
│       ├── src/album_client.c         # 上下文工厂
│       ├── src/album_atop.c           # thing.tc.* 三个 ATOP 接口封装
│       ├── src/album_storage_dl.c     # 分片 HTTPS 下载 + 三家对象存储签名 + AES 解密
│       ├── src/album_dl.c             # fileStorageDl 事件机（协议 64/65）
│       ├── src/album_internal.h       # 模块内部头
│       ├── CONTEXT.md                 # 领域词汇与协议事实（改模块前必读）
│       └── test/                      # album_atop / album_storage_dl / album_dl 三套离线测试
├── examples/posix/album/      # ★ PC 相册应用（demo）
│   ├── album_demo_main.c      # 入口：QR 配对 / 凭证复用 / 直连三元组
│   ├── album_app.c/.h         # 应用主体：DP 接线、三线程模型、轮播、云相册清单
│   ├── album_store.c/.h       # 磁盘相册库：文件 + index.json 索引、原子写、容量淘汰
│   └── album_ui.c/.h + album_ui_html.h   # 127.0.0.1:8080 浏览器查看器
├── examples/esp-idf/          # 芯片侧集成入口（album-client 已登记进 AK_SRCS）
├── pal/                       # 平台抽象层（pal_posix.c 供宿主机，pal_freertos.c 供 IDF）
├── common/                    # 日志门面、TLS 封装、coreMQTT/coreHTTP 配置
└── third_party/               # mbedTLS / cJSON / coreMQTT / coreHTTP（随仓库内置）
```

`modules/rtc-client`（RTC/TAI 实时音频）与 `modules/tuya-ble`（BLE 配网）与相册无依赖关系，
不编译也不影响本 demo。

## 3. 分层与线程模型（结构视角）

```
┌─ 应用层 examples/posix/album ────────────────────────────────┐
│ main 线程      MQTT process 循环 / DP 回显 / 轮播 / 查看器动作消费  │
│ worker 线程    tc.init 重试 / 事件处理（含下载）/ 云相册清单分页      │
│ UI 线程        8080 HTTP 查看器（只入队，不碰网络）                 │
├─ 协议层 modules/album-client（无线程、无存储、无定时器）────────┤
│ album_dl      事件队列(深4)+应答队列(深32)  ← 模块自己只有互斥锁    │
│ album_atop    ATOP 签名调用（时间戳取自 PAL UTC）                 │
│ album_storage_dl  签名 GET + AES-128-CBC 解密（调用方缓冲内零拷贝） │
├─ SDK 层 modules/iot-client + pal + common + third_party ─────┤
└──────────────────────────────────────────────────────────────┘
```

两条模块边界规约（移植/改造前先理解）：

1. **协议层通过四个存储回调与磁盘解耦**：`store_save / store_delete / store_exists /
   store_get_record`（见 `album_client.h` 的 `album_dl_config_t`）。demo 把它们接到
   `album_store.c`；换文件系统只改这一层。
2. **模块不拥有任何线程**：`album_dl_mqtt_message`（MQTT 回调线程调用）只入队；
   `album_dl_process`（worker 线程调用）一次处理一个事件；`album_dl_poll_publish`
   （main 线程调用）把应答泵上云。MQTT 客户端非线程安全，所有 publish 必须在同一个线程
   —— demo 的三线程接线即为此设计，照抄即可。

## 4. 编译

### 4.1 前置条件

| 项 | 要求 |
|---|---|
| 操作系统 | Linux 或 Windows WSL2（POSIX API + 信号 + 线程） |
| 工具链 | gcc / clang，cmake ≥ 3.13 |
| Python | python3 + `pip install jsonschema jinja2 pycryptodome cryptography`（构建期代码生成与测试 mock 用） |
| 网络 | 首次构建需拉取无外部依赖（mbedTLS 等已随仓库内置）；运行期需访问涂鸦云 |

> 仓库内含 git 子模块（mbedTLS 下嵌 `framework`）。若拿到的是浅拷贝，先执行
> `git submodule update --init --recursive`。

### 4.2 构建步骤

**注意：examples 是独立顶层工程**。根工程默认 `AGENTIC_KIT_BUILD_EXAMPLES=OFF`，
直接 `cmake --build build` 不会产出任何 demo。分两步：

```bash
# 1) 根工程：产出 SDK 库（tuya_iot_client / tuya_album_client 等）与模块测试
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo -DPython3_EXECUTABLE=$(which python3)
cmake --build build -j 4

# 2) examples 工程：产出 album_demo 可执行文件
cmake -S examples/posix -B build-examples -DPython3_EXECUTABLE=$(which python3)
cmake --build build-examples -j 4

# 确认产物（个别 demo 无预置库时会静默自我移除，album_demo 不受影响）
ls -l build-examples/album_demo
```

`-DPython3_EXECUTABLE` 建议显式指定：解释器路径在 configure 期固化为绝对路径，
之后换发行版/venv 会导致 mock 驱动的测试失效，重新跑一次 cmake 即可。

### 4.3 构建产物与源表登记（二次开发者必读）

若在 `modules/album-client/src/` 下新增 `.c`，必须**同时**登记两处，否则 ESP-IDF 目标
编译不到该文件（宿主机一切正常，烧板才暴露）：

- 根 `CMakeLists.txt` 的 `ALBUM_CLIENT_SOURCES`；
- `examples/esp-idf/components/agentic_kit/CMakeLists.txt` 的 `AK_SRCS`。

### 4.4 模块离线测试（不需要云与设备）

```bash
ctest --test-dir build -R album --output-on-failure
```

覆盖：对象存储三家签名（known-answer）、AES-128-CBC 分片解密、fileStorageDl 事件机全事件、
ATOP 封装与签名时间戳门。**不要加 `-j` 并行**：多个 mock 测试共享编译期端口常量，并行会冲突。

## 5. 运行

### 5.1 三种启动方式

```bash
cd <工程根>

# 方式一：首次配对（终端打印二维码，用涂鸦 App 扫码绑定，10 分钟超时）
./build-examples/album_demo

# 之后自动复用 album_creds.json 免配网直连
./build-examples/album_demo

# 方式二：强制重新配对
./build-examples/album_demo --pair

# 方式三：已有激活三元组，直连（可指定相册目录，默认 ./album）
./build-examples/album_demo <devid> <secret_key> <local_key> [album_dir]
```

配对成功后设备身份（devid/secret_key/local_key/schema_id）与产品 schema 会落盘，
后续运行离线可启动（联网后才连云）。

### 5.2 运行期产物（均在启动目录下）

| 文件/目录 | 内容 |
|---|---|
| `album_creds.json` | 设备三元组 + schema_id（配对后生成） |
| `album_schema.json` | 激活时云端下发的产品 DP schema |
| `album/` | 照片目录：每张照片一个文件 + `index.json`（prefix/meta/title/ts 记录） |
| `album_dp_state.json` | DP 状态快照（断电续态） |
| `album_schema_id.txt` | DP 状态对应的 schema 版本 |

### 5.3 查看器

demo 自身不渲染任何图像，程序启动后在 `127.0.0.1:8080` 提供 Web 查看器（仅本机可访问）。
浏览器打开即可看到当前播放、照片列表与本地控制。查看器的功能细节见《相册功能说明.md》§6。

### 5.4 停止

Ctrl-C（SIGINT/SIGTERM 均已接管，走干净退出路径）。

## 6. 常见问题（编译/运行）

| 现象 | 原因与处理 |
|---|---|
| 根工程编完找不到 album_demo | examples 是独立工程，见 §4.2 第二步 |
| mock 测试报“端口从未可连” | Python 解释器或依赖变了：确认 `pip list` 含四个包，重跑 cmake |
| `ctest` 并行跑挂/假绿 | 测试套件不支持 `-j`（端口冲突），串行执行 |
| 运行报 `tc.init failed` 重试 | 云端密钥传播滞后（换绑/重配后常见），程序自动 5s/10s 退避重试，等即可 |
| MQTT 反复握手失败 | CA 证书问题；程序每次重连会自动拉取新 CA（`iot_get_ca_certificate`），确认系统时间正确 |
| ATOP 请求被本地拒绝（"PAL reports UTC unavailable"） | 系统时钟未同步；Linux 下校时（`timedatectl`/NTP）后重启程序 |
| 照片推送收到但 `downloaded code=-1` | 分片下载失败（网络/对象存储），属协议预期：整文件作废，云端稍后查重补推 |

## 7. 二次开发入口提示

- **换存储**：实现四个 `store_*` 回调（参考 `album_store.c` 的原子写/索引/淘汰语义）。
- **换下载实现**：`album_dl_config_t.fetch_fragment` 注入自定义分片获取函数
  （默认走真实 HTTPS 下载）。
- **去掉查看器**：`album_ui_start/stop` 独立成对，删调用即可。
- **改 DP/产品**：`album_app.c` 顶部 DP 宏表 + `DEFAULT_SCHEMA`（正式产品应使用平台下发的
  schema，即 `album_schema.json` 的机制）。
- **移植到 RTOS**：协议层零改动（PAL + iot-client 之上），应用层按 demo 的三线程模型重接；
  详见《相册功能说明.md》§7 与仓库 `examples/esp-idf/` 组件。
