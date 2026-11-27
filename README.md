# 相册（云相册推送 / 轮播相框）功能详细流程

> 依据《相册功能文档.docx》（协议与产品契约）与仓库 `E:\Code\CDE\Agentic_kit` 当前实现
> （SDK 模块 `modules/album-client` + PC 示例 `examples/posix/album`）整理。
> 更新日期：2026-11-09。

---

## 目录

1. [总体架构：三条基础通道](#1-总体架构三条基础通道)
2. [数据与能力](#2-数据与能力)
3. [详细流程](#3-详细流程)
4. [代码结构](#4-代码结构)
5. [PC 相册编译与运行](#5-pc-相册编译与运行)
6. [运行效果](#6-运行效果)
7. [移植到芯片端的建议](#7-移植到芯片端的建议)

---

## 1. 总体架构：三条基础通道

设备与涂鸦云之间共三条通道，各司其职：

| 通道 | 协议 | 方向 | 用途 |
|---|---|---|---|
| MQTT 长连接 | MQTT over TLS（涂鸦 IoT 接入） | 双向，设备全程保持 | DP 点控制/状态、fileStorageDl 文件推送事件、OTA 指令 |
| HTTPS ATOP | HTTP POST（涂鸦设备直连云 API） | 设备→云，按需 | 文件密钥协商（tc.init）、云存储凭证获取（config.get）、云相册清单拉取 |
| 对象存储 | HTTPS GET（腾讯 COS / AWS S3 / Azure Blob） | 设备→云存储 | 照片/视频文件本体的分片下载 |

**大流量走对象存储，MQTT 只传轻量事件和指令** —— 这是理解整个链路的钥匙。

```
 App（手机）                涂鸦云                       设备（PC demo / 芯片）
    │ ①加密分片上传 │◄──── 对象存储 COS/S3/Azure ────►│ ③HTTPS GET 分片下载
    │                │                                │    + AES-128-CBC 解密
    │  DP 控制/面板   │═══ MQTT 长连接 ════════════════►│ DP 上报/回显、点播
    │                │  ②fileStorageDl 轻量事件通知     │ 协议64下发 / 协议65应答
    │                │◄─── HTTPS ATOP ────────────────│ tc.init / config.get / 清单分页
```

---

## 2. 数据与能力

### 2.1 MQTT 应用层报文与协议号

MQTT 之上是涂鸦私有 JSON 帧：payload 带 `protocol`（协议号）+ `data`：

| 协议号 | 方向 | 含义 |
|---|---|---|
| 4 | 设备→云 | DP 数据上报 |
| 5 | 云→设备 | DP 指令下发 |
| 31 | 云→设备 | DP 状态查询（设备全量回） |
| 15 / 16 | 云→设备 / 设备→云 | OTA 升级指令 / 进度上报 |
| 64 | 云→设备 | **fileStorageDl 文件推送事件**（相册扩展协议，按名称注册） |
| 65 | 设备→云 | **fileStorageDl 应答**（相框产品族；打印机族为 19） |

DP 数据核心格式是 `dps` 映射（key 为 DP ID 字符串）：

```json
// 下发（协议号 5）
{"data": {"devId": "<设备id>", "dps": {"21": true, "22": 30}}, ...}
// 上报（协议号 4）
{"devId": "<设备id>", "dps": {"21": true, "22": 30, "8": true, ...}}
```

### 2.2 DP 点表（产品定义 vs 当前 demo 映射）

产品文档定义的点表：

| DP | 类型 | 方向 | 取值 / 格式 | 含义 |
|---|---|---|---|---|
| 21 | bool | 双向 | true/false | 轮播开关 |
| 22 | value | 双向 | 3~86400 秒（默认 10） | 轮播间隔 |
| 32 | string | App→设备 | 相册文件名 | 点播指定照片/视频 |
| 98 | bool | 双向 | true/false | 屏幕开关（不持久化，开机恒亮） |
| 100 | value | 双向 | 0~100 | 屏幕亮度 |
| 101 | string | 双向 | `{"enabled":true,"start":"22:00","end":"07:00"}` | 定时开关屏计划（非法 JSON 整包丢弃） |
| 102 | string | 双向 | 云相册 ID，`""` = 播放全部 | 选择云相册播放集 |

注意：32 是一次性指令型 DP，设备不回显；21/22/100(37)/101 下发生效后设备回显确认。

> **当前产品的坑**：产品 `lf20djvss2mwrwcj` 的云端 schema（14 个 DP：1,2,3,4,8,21,22,32,33,37,101,102,103,104,105）
> **没有 DP 98/100**。PC demo（album_app.c:38-44）已把屏幕开关映射到 **DP 8**（schema 标 ro，
> SDK 不校验 mode，仍可写）、亮度映射到 **DP 37**（0~99999）。App 面板可能因此不显示这两个控制，
> 根治需平台侧补建 DP 98/100。

### 2.3 设备上报时机（协议号 4）

| 时机 | 上报内容 |
|---|---|
| MQTT 每次连接/重连成功 | 全量 `iot_dp_report_all()`（21/22/8/37/101/102） |
| 收到协议号 31 查询 | 全量回（无论查询哪些 DP） |
| App 下发 21/22/100(37)/101 生效 | 单 DP 回显 |
| 云相册清单拉取并应用成功 | 102 + 21（非空相册强制开轮播） |
| 本地息屏/唤醒 | 98（映射 DP 8；仅状态变化时发，去重） |
| 本地调节亮度 | 100（映射 DP 37） |

含义：App 面板不需要缓存设备状态，重新打开面板时下发协议号 31 查询即可拿到最新全量状态。

### 2.4 能力协商 thing.tc.init（设备→云，ATOP）

设备激活后注册文件接收能力（album_atop.c:81，接口版本 `2.0`）：

```
POST thing.tc.init  body {"skill":"<JSON字符串>"}
skill = {
  "sdkVer": "<SDK版本>",       // 缺省 "agentic-kit"
  "resolution": "1920*1080",   // PC demo 注册值；芯片端按实际屏注册
  "maxFs": 2097152,            // PC demo 2MB；产品定义图片 512KB、视频开启时 5MB
  "maxFc": 300,                // 相册容量上限
  "checksumAlg": "SHA-1",
  "allowFormats": ["jpg","jpeg"]  // PC demo 未开 mp4；芯片端开 ENABLE_CLOUD_VIDEO 后加 "mp4"
}
```

响应返回 `tckey`：base64 的 **AES-128 密钥（解码后 16 字节，每设备唯一）**，后续解密所有文件分片。
密钥服务端幂等：重复 tc.init 返回同一把 key；**重绑设备后云端 key 传播有延迟，会以签名拒绝
（SING_VALIDATE_FALED）的形式出现 —— 重试策略归应用层**（demo 中 worker 线程 5s/10s 退避重试）。

### 2.5 fileStorageDl 事件时序（MQTT 协议 64 下 / 65 上）

完整推送链路分三段：

1. App 加密分片上传云端对象存储；
2. 云端经 MQTT 扩展协议 `fileStorageDl` 发轻量事件（无文件内容）；
3. 设备 HTTPS GET 对象存储下载分片并解密。

事件序列（album_dl.c `handle_event()`，album_dl.c:336）：

| 云→设备（协议 64） | 设备→云（协议 65） | 说明 |
|---|---|---|
| `start`（sid、prefix、fc 文件总数） | `startAnswer` code=0 | 会话开始，prefix ≤16 字节 |
| `uploaded`（realFn、fragFn[]、meta、fileType、title、centerX/Y） | `downloaded` code=0/-1 | **每个文件一条**；code≠0 表示拒绝/失败 |
| `uploadFinished`（meta、succFc） | `downloadFinish` code=0 | 全部传完 |
| `heartBeat` | `heartBeat` code=0 | 会话保活 |
| `query`（realFn 数组） | 每文件回 `query` code=0/1 | 云端查重，1=设备已有 |
| `delete`（realFn 数组） | 逐文件回 `delete` code=0 | 云端发起删除 |

设备主动回报删除（用户在设备上删照片、容量淘汰时，album_dl.c:520）：

```
设备→云  {"reqType":"fileStorageDl","prefix":"<保存时记录>","meta":"<保存时记录>",
          "event":"delete","code":0,"realFn":"..."}
```

未知事件静默容忍（前向兼容），已知但未处理的事件打 WARN。

应答信封统一为
`{"protocol":65,"t":<PAL秒>,"data":{reqType:"fileStorageDl", sid(镜像), event, code, prefix?, realFn?, meta?}}`。
**绝不能在 MQTT 回调线程里直接 publish**（coreMQTT 非重入）—— 应答先进应答队列
（深度 32，实际容 31 条），由主循环 `album_dl_poll_publish()` 泵出；publish 失败的应答**留在队头**下轮重试。
事件队列深度 4（容 3），满了丢弃即丢（ac79 实机教训）。

### 2.6 对象存储分片下载（设备→云存储，HTTPS）

收到 `uploaded` 后，**每个分片**都先调 `thing.tc.config.get`（ATOP，body `{"action":1}`，
版本 2.0）取**短时凭证** `{provider, ak, sk, bucket, endpoint, token, region, path}`（凭证按分片时效，
绝不跨文件缓存），再拼 URL 按 `fragFn` 顺序 GET：

- **COS**（腾讯）：`https://<bucket>.<endpoint><path>/<fragFn>`，q-sign 签名（HMAC-SHA1，5 分钟有效期）
- **S3**（AWS）：同 URL 形态，AWS4 签名 + `UNSIGNED-PAYLOAD` + 会话 token
- **Azure Blob**：`https://<ak><endpoint><bucket><path>/<fragFn><token>`，SAS token 进 URI，
  带 `x-ms-blob-type` / `x-ms-version` 头
- OSS（阿里）/ GCS：URL 形态有文档但签名未经实机验证，**当前实现 fail-closed 返回 OPRT_NOT_SUPPORTED**

签名函数均由独立计算的 known-answer 测试锁定（album_storage_dl.c）。

### 2.7 文件本体格式（两端加解密对齐的关键）

```
[64 字节头][AES-128-CBC 密文...]
   头 = ver[4] + iv[16] + 保留[44]
   密钥 = thing.tc.init 下发的 tckey（16 字节）
   IV   = 头内 16 字节（偏移 4）
   密文长度必须是 16 的倍数（CBC 对齐），最后一个分片去 PKCS7 填充
```

设备按分片流式解密（album_storage_dl.c:203）：校验 HTTP 状态码必须 200/201、
Content-Length 与实际字节数一致、密文 16 字节对齐，然后 AES-128-CBC 解密。
**无应用层重试 —— 任何一个分片失败，整个文件作废**（回 `downloaded` code=-1），
等云端去重（query）后重推。

解密后再做魔数校验（album_dl.c:223）：图片必须 JPEG SOI（`FF D8`），视频必须在偏移 4 处有 `ftyp`。
多分片文件先组装（上限 maxFs）再校验；单分片零拷贝（明文就在工作缓冲内，偏移 64）。

### 2.8 云相册播放集（DP 102 触发的清单拉取）

App 下发 DP 102 后，设备经 ATOP 分页拉取**文件名清单**（照片本体已在本地，不下载任何东西）：

```
thing.tc.album.folder.item.get   （接口版本 1.0，待实机对齐）
请求：{"deviceId":"<devid>","t":<秒>,"cursorId":0,"pageSize":10,"albumId":"<相册id>"}
响应：{"nextCursorId":20,"totalCount":35,"albumName":"...",
       "items":[{"realFn":"a.jpg","fileType":...},{"objectKey":"path/b.jpg",...}]}
```

字段语义与设备侧规则（album_atop.c:192、album_app.c:359）：

- `nextCursorId`：数字或数字字符串均可；0/缺省/空 = 最后一页；
- `items[].realFn` 优先；无 realFn 取 `objectKey` 最后一段 `/` 之后的部分；
- 名字超过 64 字符（`ALBUM_ITEM_NAME_MAX`）的条目从页中丢弃；
- 分页：每页 10 条、最多 50 页；**任一页失败即整批放弃，保持旧播放集不变**；
- 全部成功后：清单中**只保留本地已存在的照片**，上报 DP 102（当前相册 ID）+ DP 21（非空相册强制开轮播）；
- 重启恢复（boot resume）：持久化的 DP 102 相册 ID 在下次联网成功后自动重拉一次清单。

### 2.9 App 端需要遵守的约束（设备侧硬限制）

| 项 | 限制 |
|---|---|
| 图片格式 | jpg / jpeg（PNG 设备能收但未向云端声明，别推） |
| 视频格式 | mp4（设备能力声明 allow_mp4 后才支持；PC demo 当前未开） |
| 单文件大小 | ≤ maxFs（PC demo 注册 2MB；产品定义图片 512KB、视频 5MB） |
| 文件名 | 叶子名，≤64 字节，不能含 `/` 和 `..`；同名重推 = 覆盖旧文件 |
| 相册容量 | maxFc（300 张），超出设备自动淘汰最旧（并回报云端删除） |
| title | ≤128 字节（超长截断），随文件持久化，可在设备上查看 |
| 批量推送 | 设备逐文件串行处理；会话超 120 秒设备端强制解锁 UI |

---

## 3. 详细流程

### 3.1 配网与激活（首次运行，album_demo_main.c）

```
1. 运行 album_demo（无保存凭证）
2. 向云端取二维码 URL（iot_get_qrcode_info，测试授权码 uuid/authkey/产品 lf20djvss2mwrwcj）
3. 终端打印二维码 → 涂鸦 App 扫码绑定到家庭（10 分钟超时）
4. 云端下发设备身份：devid / secret_key / local_key / schema_id + 产品 schema
5. 保存 album_creds.json + album_schema.json，下次运行免配网直连
   （./album_demo --pair 强制重新配对；也可直接带参运行 ./album_demo <devid> <secret> <local> [dir]）
```

设备用该身份与涂鸦 MQTT broker 建立 TLS 长连接（demo 首次连接前自动拉取 CA 证书，
`iot_get_ca_certificate`，防云端证书轮换后永远握手失败），此后靠心跳保活、断线自动重连（应用层循环）。

### 3.2 稳态运行（三线程模型，album_app.c:1-14）

```
main 线程（唯一 MQTT 线程）
 ├─ 断线时: 拉取 CA → iot_client_connect() → 成功后 iot_dp_report_all() 全量上报
 │          └─ 首次联网做 DP 102 boot-resume（重拉云相册清单）
 ├─ iot_client_process(100ms)        ← 所有 MQTT 回调在此线程触发
 ├─ album_dl_poll_publish()          ← fileStorageDl 应答出队上云
 ├─ 消费 UI 动作队列（本地点改 DP 并上报 / 本地删除并回报云端 / 点播）
 ├─ 消费待办标记：echo 回显、协议31全量回、101 非法回滚、102 上报+强制轮播、点播定位
 └─ 轮播 tick：开关全开 && 到达间隔(3~86400s，默认10s) → 下一张（终端打印文件名）

worker 线程
 ├─ album_dl_start：tc.init（失败 5s/10s 退避重试，rebind key 滞后）
 └─ 循环：album_dl_process()（一次至多一个事件；uploaded 内含下载+解密，可阻塞数秒）
          + 取 g_pend.fetch_album → fetch_cloud_album() 分页拉清单（≤50页）

UI 线程（album_ui.c）
 └─ 127.0.0.1:8080 极简 HTTP 服务（浏览器 viewer），动作只入队、由 main 线程执行
```

**铁律**：回调（MQTT 线程）只置标记/入队，所有上云动作延迟到 main 线程 —— coreMQTT 无锁、
`struct mqtt_client` 非线程安全，一条 PUBLISH 是多次 transport write。

### 3.3 照片推送全流程（App 推一张照片）

```mermaid
sequenceDiagram
    participant App
    participant Cloud as 涂鸦云
    participant Dev as 设备(main+worker)
    participant OSS as 对象存储

    Note over Dev: 启动时 worker 已 tc.init 拿到 tckey
    App->>OSS: ①加密分片上传（64B头+AES-CBC）
    App->>Cloud: 上传完成
    Cloud->>Dev: MQTT 协议64 {"event":"uploaded", realFn, fragFn[], meta, fileType, title}
    Note over Dev: MQTT回调线程: 过滤协议64 → 原文入事件队列(深度4)
    Note over Dev: worker: album_dl_process 取出
    loop 每个 fragFn
        Dev->>Cloud: ATOP thing.tc.config.get {"action":1}
        Cloud-->>Dev: {provider,ak,sk,bucket,endpoint,token,region,path}
        Dev->>OSS: HTTPS GET 分片（COS q-sign / S3 AWS4 / Azure SAS）
        OSS-->>Dev: 200/201, 密文
        Note over Dev: 64B头取IV → AES-128-CBC(tckey)解密 → 去PKCS7
    end
    Note over Dev: 多分片组装(≤maxFs) → JPEG SOI/ftyp 魔数校验
    Note over Dev: store_save: 原子写(.tmp→rename)+索引+容量淘汰(回报云端删除)
    Dev-->>Cloud: ②MQTT 协议65 {"event":"downloaded","code":0,"realFn":...}
    Note over Dev: 应答经应答队列(深度32)由 main 线程泵出
    Cloud->>Dev: {"event":"uploadFinished"} → Dev 回 downloadFinish
    Cloud->>Dev: {"event":"query","realFn":[...]}（下次重推前查重）
    Dev-->>Cloud: 每文件 {"event":"query","code":1}（1=已有，避免重复下载）
```

失败语义：任一分片 HTTP 失败/长度非法/魔数不符/超 maxFs → 该文件整体作废，
`downloaded` 回 code=-1；云端后续靠 query 查重再补推。

### 3.4 云相册切换流程（App 选相册）

```
App 下发 DP 102 = "<albumId>"（或 "" 播放全部）
  → on_dp_downlink 置 g_pend.fetch_album=1
  → worker fetch_cloud_album: 分页(10条/页,≤50页) thing.tc.album.folder.item.get
      每条取 realFn（无则 objectKey 末段），只保留本地已存在的照片
      任一页失败 → 整批放弃，保持旧播放集
  → 成功: 替换播放集 → 上报 DP 102
      非空相册: 强制 DP 21=true 并上报（产品规则）
      空串:    cloud_count=0，播放全部本地照片
```

### 3.5 点播与本地删除

- **点播（App）**：DP 32 = 文件名 → main 线程在当前播放序列（云相册集或全量）中定位，
  找到则跳转，找不到打印 `point-play not in album`。一次性指令，不回显。
- **点播（viewer）**：`POST /api/play?name=` → 同一队列同一处理；页面随即快照刷新，
  并把点击保持 4 秒防抖（viewer 点击不会立刻被轮播翻走）。
- **本地删除（viewer）**：`POST /api/delete?name=` → main 线程删文件+索引 →
  `album_dl_report_delete`（带保存时的 prefix/meta 回报云端，云端同步两端清单）。
  本地容量淘汰（>300 张删最旧）走同一条回报路径。
- **本地改亮度/息屏（viewer）**：只允许 DP 8/37 → `iot_dp_set` + `iot_dp_report`（产品规则：本地变更需上报）。

### 3.6 DP 下发处理表（on_dp_downlink，album_app.c:300）

| DP | 处理 |
|---|---|
| 21 / 22 / 37(亮度) / 8(屏) | 置回显标记，main 线程 `iot_dp_report` 回显 |
| 101 | JSON 合法 → 回显；非法 → **整包丢弃**，main 线程回滚到上一个合法值 |
| 32 | 一次性点播，不回显 |
| 102 | 置 fetch_album，worker 拉清单，成功后回显 102（+强制 21 开） |

---

## 4. 代码结构

### 4.1 SDK 模块 `modules/album-client`（平台无关，纯协议层）

| 文件 | 职责 |
|---|---|
| [album_client.c](../../Code/CDE/Agentic_kit/modules/album-client/src/album_client.c) | 上下文工厂（借用 iot_client + PAL） |
| [album_atop.c](../../Code/CDE/Agentic_kit/modules/album-client/src/album_atop.c) | ATOP 调用封装：tc.init / config.get / 清单分页；签名时间戳门（PAL UTC 不可用拒签） |
| [album_storage_dl.c](../../Code/CDE/Agentic_kit/modules/album-client/src/album_storage_dl.c) | HTTPS 分片下载 + COS/S3/Azure 三家签名 + AES-128-CBC 解密（调用方缓冲内零拷贝） |
| [album_dl.c](../../Code/CDE/Agentic_kit/modules/album-client/src/album_dl.c) | fileStorageDl 事件机：协议64过滤入队、事件处理、协议65应答队列、删除回报 |
| [album_client.h](../../Code/CDE/Agentic_kit/modules/album-client/include/album_client.h) | 公共 API（存储回调缝 `store_save/delete/exists/get_record`、可注入 `fetch_fragment` 测试缝） |

模块无线程、无存储、无定时器、无重试 —— 调度全归应用。CMake 目标 `tuya_album_client`，
**已进 ESP-IDF 组件源列表**（examples/esp-idf/components/agentic_kit/CMakeLists.txt:8-12），
芯片端可直接复用。

### 4.2 PC 示例 `examples/posix/album`

| 文件 | 职责 |
|---|---|
| [album_demo_main.c](../../Code/CDE/Agentic_kit/examples/posix/album/album_demo_main.c) | 入口：QR 配对（终端二维码）/ 凭证复用 / 参数直连；凭证+schema 持久化 |
| [album_app.c](../../Code/CDE/Agentic_kit/examples/posix/album/album_app.c) | 应用主体：DP 胶水、三线程模型、云相册拉取、轮播、DP/状态持久化（dp-management 模式） |
| [album_store.c](../../Code/CDE/Agentic_kit/examples/posix/album/album_store.c) | 磁盘相册库：目录 + index.json（prefix/meta/title/ts）、原子写、孤儿收养、容量淘汰、互斥锁 |
| [album_ui.c](../../Code/CDE/Agentic_kit/examples/posix/album/album_ui.c) | 127.0.0.1:8080 viewer：单页 HTML + /api/state 快照 + /photo/ 文件 + set/play/delete 接口 |

模块测试：`modules/album-client/test/`（album_atop_test / album_storage_dl_test / album_dl_test，
签名与协议均离线 known-answer 锁定）。

---

## 5. PC 相册编译与运行

### 5.1 环境

demo 是 POSIX 程序，**在 WSL（Linux）里编译运行**（Windows 侧仓库为源码本体）。
当前实际环境：`~/agentic_kit`（Windows 仓库的手工拷贝，非 git），构建目录 `build-examples`。

依赖：cmake ≥ 3.x、C 编译器、python3（含 jsonschema/jinja2/pycryptodome/cryptography，
供 mock 与代码生成用）、node 不需要（docs-site 才要）。

### 5.2 编译步骤

examples 是独立顶层工程（根工程默认 `AGENTIC_KIT_BUILD_EXAMPLES=OFF` 不编 examples）：

```bash
cd ~/agentic_kit

# 1) 根工程：编出 SDK 库（tuya_iot_client / tuya_album_client 等）
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo -DPython3_EXECUTABLE=$(which python3)
cmake --build build -j 4

# 2) examples 工程：编出 album_demo
cmake -S examples/posix -B build-examples -DPython3_EXECUTABLE=$(which python3)
cmake --build build-examples -j 4

# 确认产物存在（有些 demo 无预编译库会静默移除自己，album_demo 不受影响）
ls -l build-examples/album_demo
```

同步 Windows 侧改动到 WSL 拷贝（日常开发流）：

```bash
cp /mnt/e/Code/CDE/Agentic_kit/<改动文件> ~/agentic_kit/<对应路径>/
md5sum /mnt/e/.../<文件> ~/agentic_kit/<文件>   # 校验一致
```

### 5.3 运行

```bash
cd ~/agentic_kit

# 首次：二维码配对（终端打印 QR，涂鸦 App 扫码，10 分钟超时）
./build-examples/album_demo

# 之后：复用 album_creds.json 免配网直连
./build-examples/album_demo

# 强制重新配对 / 指定相册目录 / 直连三元组
./build-examples/album_demo --pair
./build-examples/album_demo my_album_dir
./build-examples/album_demo <devid> <secret_key> <local_key> [album_dir]
```

产物文件（运行目录下）：`album_creds.json`（三元组+schema_id）、`album_schema.json`（产品 schema）、
`album/`（照片目录 + `index.json` 索引）、`album_dp_state.json` / `album_schema_id.txt`（DP 状态持久化）。

viewer 监听 WSL 内 `127.0.0.1:8080`，经 wslrelay 转发后 Windows 浏览器直接开
`http://127.0.0.1:8080`。

---

## 6. 运行效果

### 6.1 终端日志（典型一次运行）

```text
=== PC photo album demo ===
album    : album
using saved credentials (album_creds.json)
devid    : xxxxxxxx

[album-app] album: 12 photo(s) in album
album-app viewer on http://127.0.0.1:8080
[album-app] running: DPs 21/22/32/8/37/101/102, fileStorageDl pushes, cloud albums
[album-app] tc.init failed (-11), attempt 1            ← rebind key 滞后时可见，5s 后重试
[album-app] MQTT connected; reporting full state
[album-app] resuming cloud album 'xxxx' from persisted state   ← 有持久化 DP102 时
[album] fileStorageDl event: uploaded
[store] saved photo001.jpg (248320 bytes)               ← 收到推送，解密落盘
[album-app] echoed DP 21                                 ← App 开关轮播，回显
[album-app] cloud album 'xxxx': 8 local photos in set   ← 切换云相册成功
[album-app] cloud album applied: 'xxxx'
[album-app] point-play -> sunset.jpg                     ← App/viewer 点播
[album-app] now showing: sunset.jpg                      ← 轮播 tick（每 interval 秒）
[store] deleted old_photo.jpg                            ← 容量淘汰/手动删除
```

### 6.2 浏览器 viewer（http://127.0.0.1:8080，标题"PC 相册"）

单页 HTML（album_ui_html.h），JS 定时 `tick()` 轮询 `/api/state`（快照 JSON：
`dps`（7 个 DP 当前值）、`current`（当前播放文件）、`photos`（文件列表）、`titles`（照片描述））：

- **当前照片大图**：`/photo/<name>` 直接取解密后的原图（jpg/png/mp4 按 MIME 提供）；
- **照片列表**：全部本地照片 + title，支持单张**点播**（进入设备轮播序列）与**删除**（同步回报云端）；
- **设备控制**：屏幕开关（DP 8）、亮度滑条（DP 37）—— 即设备本地面板等效物，
  点击经 `/api/set` 入队由主线程执行并上报；
- **点播保持**：viewer 点击后快照立即刷新且保持 4 秒，避免被轮播立即翻走；
- 操作非法（名字不合法、DP 不在 8/37 白名单）返回 400 `rejected`。

viewer 只绑 127.0.0.1（本机调试用，不对外）。

### 6.3 App 侧联动效果

- 涂鸦 App 扫码配对 → 面板下发协议 31，设备全量回状态，面板即刷新；
- 面板推照片（jpg ≤2MB）→ 数秒内设备日志出现 uploaded → saved，viewer 列表出现新照片；
- 面板切云相册（DP 102）→ 设备拉清单、强制开轮播（DP 21），面板收到 102/21 回显；
- 面板开关轮播/调间隔（DP 21/22）→ 设备回显，轮播间隔即时生效；
- 注意：因产品 schema 缺 DP 98/100，屏幕开关/亮度在面板上可能不显示（已映射 8/37）。

---

## 7. 移植到芯片端的建议

SDK 协议层（modules/album-client）平台无关且**已进 ESP-IDF 组件**（约定：每个新 `.c`
须同时进根 CMakeLists 与 `examples/esp-idf/components/agentic_kit/CMakeLists.txt` 的 AK_SRCS），
移植工作集中在应用层。按优先级：

### 7.1 直接复用（零改动）

- album_atop / album_storage_dl / album_dl 整个 `tuya_album_client`：走 PAL（malloc/mutex/log/sleep），
  FreeRTOS PAL（pal_freertos.c）现成；ESP-IDF 每个应用自带 `get_default_pal()`。
- DP 处理、回显/上报时机、协议 31 应答逻辑（照抄 album_app.c 的 main-loop 模式）。

### 7.2 需要重写的三块（PC demo 的 app 层）

| PC 实现 | 芯片端替代 |
|---|---|
| album_store.c（stdio 目录+index.json） | littlefs/FATFS 分区 + 索引文件；**保留**原子写（.tmp→rename）、孤儿收养、容量淘汰+云端删除回报语义 |
| album_ui.c（HTTP viewer） | LCD 渲染层：LVGL/原生 framebuffer + JPEG 解码（TJpgDec 轻量或硬件 JPEG）；viewer 可整体丢弃 |
| 终端轮播打印 | 解码上屏 + 亮度 PWM（DP 37→背光）+ 息屏（DP 8/98）+ 定时计划（DP 101 的 start/end 判定） |

线程模型照搬：**main 任务**（`iot_client_process` + `album_dl_poll_publish` + 回显/轮播 tick）+
**worker 任务**（`album_dl_process` + 清单分页 + tc.init 重试）。MQTT 回调只入队，
任何 `iot_client_publish` 只在 main 任务 —— coreMQTT 无锁，违反即数据竞争，且所有 ctest
单线程看不到。

### 7.3 内存预算（关键约束）

| 项 | 大小 | 说明 |
|---|---|---|
| dl_buf 工作缓冲 | `max_fs + 64 + 16 + 1024` 字节 | `album_dl_buffer_size()`；demo 2MB → 需 PSRAM |
| 多分片组装缓冲 | 再一个 max_fs | 仅多分片文件；单分片零拷贝 —— **把云端分片大小控制在单分片内可省一半** |
| album_storage_config_t | ~1.3KB（token 768） | 栈上，勿放小栈任务 |
| 技能声明 max_fs | 建议 512KB（图片） | 芯片端把 resolution 按真实屏（如 480*320）注册，云端按分辨率压缩，天然减小文件 |

视频（mp4，maxFs 5MB）需 PSRAM + 硬件解码评估，首版建议不开（`allow_mp4=false`，
云端直接拒绝视频推送）。

### 7.4 时钟、TLS 与证书

- **UTC 是硬前置**：`album_call` 用 PAL `wal_clock_time` 签名，UTC 不可用时**拒发** tc 请求
  （ALBUM_UTC_FLOOR_MS 门）。芯片端必须 SNTP 同步后才 tc.init；FreeRTOS PAL 的 UTC 回调
  读 libc `gettimeofday`，需应用维护 RTC/SNTP，并暴露给 mbedTLS（证书时间校验）。
  签名要求 body `t` 与 URL `t` 同秒 —— 秒边界跨越表现为可重试的 `SING_VALIDATE_FALED`。
- MQTT 连接用完整 TLS + CA（复用 `iot_get_ca_certificate` 刷新逻辑）；分片下载按 ac79 实机
  profile：TLS1.2 + Tuya cipher 列表、不校验 peer（tckey 自带机密性）——mbedTLS 裁剪可省
  X.509 验证路径，但 OTA/MQTT 路径不要动。
- 凭证三元组（devid/secret_key/local_key）**三件一起持久化**在 NVS/分区，
  local_key 错只会"连上但全聋"，产线测试要验证 round-trip 解密而非只看 CONNECT 成功。

### 7.5 产品/schema 收尾

- 推动平台为产品补 **DP 98（屏幕开关）/ DP 100（亮度）**，去掉 8/37 临时映射；
  否则 App 面板缺控制。DP 101/102 maxlen 64 够用。
- DP 状态与 schema **同事务持久化**（SDK 不变量：两份数据描述不同 schema 时，下次启动
  `iot_dp_validate_json` 整包丢弃 DP 状态）；schema 更新回调里同时存 schema + 重转储 DP 状态。
- 开机后用 `iot_dp_report_all()`（不是 `_dirty`，脏位不持久化、恢复后全 clean）。

### 7.6 失败语义与体验（照协议实现，勿"优化"）

- 任一分片失败整文件作废、无应用层重试 —— 弱网靠云端 query 查重补推，设备别自己加对
  对象存储的重试（凭证是分片时效的，重试也要先 config.get）。
- tc.init 失败退避重试归应用（rebind key 滞后）；会话超 120 秒强制解锁 UI，别卡显示。
- 下载在 worker 任务、可阻塞数秒：喂狗、UI 不等它；应答队列 publish 失败留队头重试
  （丢应答会让云端会话挂死）。
- `title` 是唯一"超长截断"字段，其余字段超长一律整调用失败 —— 别改成静默截断。

### 7.7 移植验证清单

1. `ctest -R album`（模块离线测试：签名 known-answer、事件机、解密）全绿；
2. 真机：配对 → tc.init 拿 tckey → App 推 1 张 jpg → 落盘+downloaded code=0 → 上屏；
3. 多分片大图（>1 分片阈值）组装、断网中断推送（整文件作废后云端补推）、query 查重不重复下载；
4. 云相册切换 + 重启 boot-resume；本地删除同步两端清单；
5. DP 21/22/8/37/101/102 全回路（下发回显、协议 31 全量回、非法 101 整包丢弃回滚）；
6. 弱网：MQTT 断线重连后 report_all、CA 轮换后 `iot_get_ca_certificate` 恢复。
