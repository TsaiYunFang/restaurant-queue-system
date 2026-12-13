# Client 與測試模組規格書（D 組）

> 專題：高併發主從式網路服務系統 — 餐廳排隊系統
> 模組負責：D｜正常 Client、多執行緒壓力測試、效能統計、集中測試與截圖
> 執行環境：Ubuntu／WSL（Linux），C 語言（C11），gcc


---

## 1. 模組範圍

### 1.1 本模組負責

| 項目 | 說明 |
|------|------|
| 正常 Client（`client/client.c`） | 啟動時選擇身分：顧客（取號、查詢）、店員（叫號、查詢、統計）；顧客取號後有背景 thread 定期查詢排隊狀態 |
| 壓力測試（`tests/test_stress.c`） | 建立至少 100 條 TCP 連線，全部連上後**同時**送出取號請求，驗證號碼唯一 |
| 效能統計（加分） | 成功／失敗數、平均與 P95 Latency、Throughput（標明計時範圍） |
| 錯誤封包測試（選用，尚未實作） | 規劃送出 CRC 錯誤、未知 OpCode、長度錯誤、截斷封包以驗證 Server 容錯（見 §6） |
| 集中測試與截圖 | 依 §8 驗證整合功能，整理真實測試結果、截圖與數據給報告和 PPT |

### 1.2 在系統中的位置

```
 ┌──────────── bin/client ─────────────┐      ┌──────── bin/stress_test ────────┐
 │ 主 thread：顧客或店員專屬選單          │      │ Thread 1..N：各自一條 TCP 連線   │
 │ 背景 thread：每 3 秒 QUERY 一次       │      │ barrier 同步 → 同時送 OP_TAKE    │
 └──────────────┬──────────────────────┘      └────────────────┬────────────────┘
                │ send_request() / recv_reply()（A 的 libcommon.a） │
                ▼                                                  ▼
        ┌────────────────── TCP 127.0.0.1:9000 ──────────────────────┐
        │  Server master accept → fork child → 處理 1 個請求 → 關閉     │  ← B
        │                  queue_process_request()                   │  ← C
        └────────────────────────────────────────────────────────────┘
```

**重要**：依 A 的 SPEC，Server 的 child **每條連線只處理一個請求就關閉**。所以 Client 的每一次操作都要：
`connect` → `send_request` → `recv_reply` → `close`，不能重複使用同一條連線。

---

## 2. 技術選型

| 決策 | 選擇 | 理由 |
|------|------|------|
| 多執行緒 | POSIX `pthread` | SPEC 規定；編譯加 `-pthread` |
| 同時起跑 | `pthread_barrier_t` | 等全部 thread 連線完成後才一起送出，才是真正的「同時」 |
| 計時 | `clock_gettime(CLOCK_MONOTONIC)` | 不受系統時間調整影響；和 C 模組使用同一種時鐘 |
| 逾時 | `setsockopt(SO_RCVTIMEO / SO_SNDTIMEO)` 設 5 秒 | 與 B 的 Server 逾時一致；Server 沒回應時不會卡死 |
| SIGPIPE | 程式開頭 `signal(SIGPIPE, SIG_IGN)` | Server 先關閉連線時，寫入不會讓 Client 直接被終止（SPEC 要求避免 SIGPIPE） |
| 背景 thread 停止旗標 | C11 `<stdatomic.h>` 的 `atomic_bool` | 主 thread 設旗標，背景 thread 讀取，不需要額外上鎖 |
| 結果收集 | 每個 thread 寫入自己的陣列格子 | 不共用變數，就不需要鎖，也不會影響測到的延遲 |

---

## 3. 會用到的共用定義

### 3.1 來自 A：`common/protocol.h`（**已在 SPEC 寫死，不可改**）

```c
#include <stdint.h>

typedef struct {
    uint32_t status;          /* 結果碼，見 §3.3 */
    uint32_t ticket;          /* TAKE：新號碼；CALL：叫到的號碼；其他填 0 */
    uint32_t current;         /* 目前叫到幾號（0 = 尚未叫號） */
    uint32_t waiting;         /* 目前等待人數 */
    uint32_t total_requests;  /* Server 累計處理的請求數 */
} QueueReply;

int send_request(int fd, uint16_t opcode);
int recv_reply(int fd, uint16_t *opcode, QueueReply *reply);
/* 回傳值：0 成功、-1 I/O 錯誤或截斷、-2 CRC 錯誤、
 *        -3 長度不合法（安全範圍內）、-4 長度過大（應立即關閉） */
```

Client **只會用到** `send_request()` 和 `recv_reply()`。`recv_request()`、`send_reply()` 是 Server 用的。

### 3.2 封包格式（了解即可，實際由 A 的函式處理）

```
Request : [body_len=0 (4B)][opcode (2B)][crc32 (4B)]                         共 10 bytes
Response: [body_len=20(4B)][opcode (2B)][crc32 (4B)][status][ticket][current][waiting][total_requests]
                                                     └──────────── 5 × uint32 = 20 bytes ────────────┘
```

- 所有整數為 unsigned、big-endian。
- CRC-32/ISO-HDLC，範圍為 Header 前 6 bytes 加 Body（不含 CRC 欄位本身）。
- **Request 沒有 Body**，所以查詢時**送不出「我的號碼」**，「前面還有幾人」由 Client 自己算（§4.3）。
- 回應的 opcode 會和請求相同，Client 收到後要檢查。

### 3.3 OpCode 與 status 常數

| 值 | OpCode 名稱（採 C 的命名） | A 的名稱 | 成功時看哪些欄位 |
|----|----------------------------|----------|------------------|
| 1 | `OP_TAKE` | TAKE_NUMBER | `ticket`、`current`、`waiting` |
| 2 | `OP_QUERY` | QUERY_STATUS | `current`、`waiting` |
| 3 | `OP_CALL` | CALL_NEXT | `ticket`、`waiting` |
| 4 | `OP_STATS` | GET_STATS | `total_requests` |

| 值 | status 名稱 | 意義 | Client 顯示 |
|----|---------------------|------|-------------|
| 0 | `ST_OK` | 成功 | 正常結果 |
| 1 | `ST_EMPTY` | 無人等待（叫號時） | 「目前沒有客人在排隊」 |
| 2 | `ST_BAD_OPCODE` | 未知的 OpCode | 「指令錯誤」 |
| 3 | `ST_BAD_CRC` | CRC 驗證失敗 | 「封包損毀」 |
| 4 | `ST_BAD_LENGTH` | 長度錯誤 | 「封包長度錯誤」 |
| 5 | `ST_INTERNAL_ERROR` | Server 內部錯誤 | 「伺服器錯誤」 |
| 其他 | — | 未定義（例如之後若新增 FULL） | 「未知狀態 (n)」，不可當掉 |

Client 依目前協定名稱使用 `ST_*` 常數。`QUEUE_ERR_*` 是 Queue API 的回傳碼，不是封包內的 status。

### 3.4 A 與 C 命名不同的地方（本文件的採用結果）

| 項目 | 封包欄位 | Queue／Client 用語 |
|------|----------|-------------------|
| OpCode | `OP_TAKE`、`OP_QUERY`、`OP_CALL`、`OP_STATS` | 對應取號、查詢、叫號、統計 |
| 目前叫號 | `current` | Queue 欄位為 `current_called` |
| 等待人數 | `waiting` | Queue 欄位為 `waiting_count` |
| 號碼 | `ticket` | Queue／Client 常用 `ticket_no` |
| 前方等待人數 | 回應不提供 | Client 以 `ticket - current - 1` 計算 |

`common/protocol.h` 必須提供上述 `QueueReply` 欄位及 Client 使用的 OpCode/status 常數；目前工作目錄尚未包含 `common/`，完整建置待 A 的共用協定程式合入後驗證。

---

## 4. 正常 Client：`client/client.c`

### 4.1 執行方式與身分

```bash
./bin/client 127.0.0.1 9000            # SPEC 規定的格式：啟動後詢問身分
./bin/client 127.0.0.1 9000 customer   # 直接進入顧客模式
./bin/client 127.0.0.1 9000 staff      # 直接進入店員模式（Demo 方便）
```

參數錯誤時印出用法並結束（回傳 1）。

| 身分 | 可用功能 |
|------|----------|
| 顧客 | 1 取號、2 查詢排隊狀態；取號後背景 thread 自動通知 |
| 店員 | 1 叫下一位、2 查詢排隊狀態、3 查看伺服器統計 |

> 身分只是**介面上的分流**，只顯示該身分可用的功能。依 SPEC §2，CALL_NEXT **不實作身分驗證**，Server 不會檢查請求來自顧客或店員。報告中不可稱為「權限控管」。

### 4.2 共用的單次請求函式

Client 的單次操作都透過此函式（`static`；壓測程式另有自己的同名 helper）：

```c
static int do_request(uint16_t opcode, QueueReply *out);
```

流程：
1. `socket()` → `connect()`；失敗回傳 `-10`（連線失敗）。
2. `setsockopt` 設定 5 秒收送逾時。
3. `send_request(fd, opcode)`；失敗就關閉並回傳該錯誤碼。
4. `recv_reply(fd, &op, out)`；失敗就關閉並回傳該錯誤碼（逾時會以 -1 回來）。
5. 檢查 `op == opcode`，不符回傳 `-11`。
6. `close(fd)`，回傳 0。

> 注意：`do_request` 回傳 0 只代表**封包收送成功**，業務結果還要看 `out->status`（例如叫號時可能是 `ST_EMPTY`）。

### 4.3 選單與顯示

啟動時（未指定身分）：
```
請選擇身分：
1. 顧客
2. 店員
0. 離開
>
```

顧客選單：
```
===== 餐廳排隊系統（顧客）=====
1. 取號
2. 查詢排隊狀態
0. 離開
>
```

店員選單：
```
===== 餐廳排隊系統（店員）=====
1. 叫下一位
2. 查詢排隊狀態
3. 查看伺服器統計
0. 離開
>
```

| 功能 | 送出 | 成功時顯示 |
|------|------|------------|
| 取號（顧客） | `OP_TAKE` | `您的號碼：#37，前面還有 5 位`；記住 `ticket_no`，並啟動背景查詢 thread |
| 查詢（顧客、店員） | `OP_QUERY` | `目前叫號：#33，等待人數：8`；顧客若已取號，再加上 `您前面還有 3 位` 或 `已輪到您` |
| 叫號（店員） | `OP_CALL` | `請 #33 號客人入座，還有 7 位等待`；`ST_EMPTY` 時顯示 `目前沒有客人在排隊` |
| 統計（店員） | `OP_STATS` | `伺服器累計請求數：123` |
| 0 離開 | — | 停止背景 thread 後結束 |

**「前面還有幾人」的算法**（Request 沒有 Body，只能由 Client 計算）：

```c
if (ticket_no == 0)              /* 尚未取號 */          → 不顯示
else if (ticket_no <= current)   /* 已叫過 */            → "已輪到您"
else                             ahead = ticket_no - current - 1;
```

和 C 的 `queue_query` 中 `ahead = ticket_no - current_called - 1` 的公式相同。因為本系統不做取消排隊，這個算法一定正確。

連線失敗或收到錯誤時要印出明確訊息（例如 `無法連線到伺服器 127.0.0.1:9000`），**不可直接結束或當掉**，回到選單讓使用者重試。

### 4.4 背景查詢 thread

SPEC 允許「正常模式在選單之外，以背景 thread 定期查詢狀態（獨立 TCP socket）」。這也是 Client 端**系統內 multi-thread** 的展示點。

| 項目 | 規格 |
|------|------|
| 啟動時機 | 取號成功後啟動；若 thread 已執行就沿用，若已結束則 join 後重新啟動 |
| 工作 | 每 3 秒呼叫一次 `do_request(..., OP_QUERY, ...)`，每次都是新的連線 |
| 顯示 | **只在狀態有變化時**印出，避免洗版：`[通知] 目前叫號 #35，您前面還有 1 位` |
| 輪到時 | `current >= ticket_no` 時印出 `[通知] 輪到您了！請 #37 號入座`，之後該 thread 結束 |
| Server 斷線 | 印一次 `[通知] 與伺服器失去連線，持續重試中`；恢復後印 `[通知] 已重新連線`（下一次查詢成功即算恢復，因為本來就每次重新連線） |
| 停止 | 主 thread 選 0 時設定 `atomic_bool stop = true`，再 `pthread_join` |
| 睡眠 | 3 秒拆成 30 次 100 ms 的 `nanosleep`，每次檢查 `stop`，讓離開時不必等滿 3 秒 |

共享變數：
- `ticket_no`、取號時的 `current`：以 C11 atomic 儲存，主 thread 更新、背景 thread 讀取。
- 輸出畫面：主 thread 和背景 thread 都會 `printf`，用一把 `pthread_mutex_t print_lock` 保護，避免兩行文字交錯。

---

## 5. 壓力測試：`tests/test_stress.c`

### 5.1 執行方式

```bash
./bin/stress_test 127.0.0.1 9000 100          # SPEC 規定的格式
./bin/stress_test 127.0.0.1 9000 1000         # 加大壓力
./bin/stress_test 127.0.0.1 9000 100 result.csv   # （選用）第 4 個參數：輸出每筆結果到 CSV
```

- 連線數 N 為 1 到 20000；每個 thread 使用 256 KiB stack。實際可執行數量仍受系統資源限制。
- Queue 同時等待容量為 4096；若要讓所有 TAKE 都成功，N 不可超過容量（除非測試期間另有店員叫號）。
- **驗收測試必須在「剛啟動的 Server」上執行**，否則號碼不會從 1 開始。

### 5.2 每個 thread 的結果

```c
typedef struct {
    int      id;            /* thread 編號 0..N-1 */
    int      connected;     /* 1 = 連線成功 */
    int      rc;            /* send_request／recv_reply 的錯誤碼，0 = 收送成功 */
    uint32_t status;        /* 回應的 status */
    uint32_t ticket_no;     /* 拿到的號碼 */
    int64_t  t_send_ns;     /* 呼叫 send_request 前的時間 */
    int64_t  t_recv_ns;     /* recv_reply 完成後的時間 */
} result_t;

static result_t *results;   /* malloc(N * sizeof(result_t))，每個 thread 只寫自己那格 */
```

### 5.3 執行流程

```
主 thread                                      Worker thread i（共 N 個）
─────────────────────────────────────────     ─────────────────────────────────
1. 解析參數、signal(SIGPIPE, SIG_IGN)
2. pthread_barrier_init(&bar, NULL, N + 1)
3. 建立 N 個 thread ───────────────────────▶  a. socket + connect（設 5 秒逾時）
                                              b. 記錄 connected = 0/1
4. pthread_barrier_wait(&bar) ◀──────────────  c. pthread_barrier_wait(&bar)   ← 全部到齊才放行
   記錄 t_start                               d. 若有連線：記 t_send → send_request(OP_TAKE)
                                                 → recv_reply → 記 t_recv → close
5. pthread_join 全部 ◀───────────────────────  e. 結束
   記錄 t_joined
6. 統計、驗證（§5.4、§5.5）
7. 額外送一次 OP_STATS、再送一次 OP_QUERY 並印出（先 STATS，數字才對應 SPEC 的 N+1）
8. 回傳 0（全部通過）或 1（有失敗）
```

要點：
- **barrier 數量是 N+1**（N 個 worker 加上主 thread），主 thread 才能在放行瞬間記錄 `t_start`。
- **連線失敗的 thread 也必須呼叫 `pthread_barrier_wait`**，否則其他 thread 會永遠卡住。到 barrier 後再直接結束即可。
- 連線在 barrier **之前**建立、請求在 barrier **之後**送出，符合 SPEC「100 條 TCP 連線先建立再同步送出請求」。
- 這裡不能用 `do_request()`，因為連線和送出要拆在 barrier 兩邊。
- 每個 thread 的 stack 由 `pthread_attr_setstacksize` 設為 256 KiB。

### 5.4 效能統計（加分項目）

| 指標 | 算法 | 計時範圍（報告要寫明） |
|------|------|------------------------|
| 成功數 | `connected && rc == 0 && status == ST_OK` 的筆數 | — |
| 失敗數 | N − 成功數，另外分別列出：連線失敗、收送失敗、status 非 OK | — |
| 平均 Latency | 成功筆數的 `(t_recv − t_send)` 平均 | 單一請求：`send_request` 前到 `recv_reply` 完成，**不含建立連線** |
| 最小／最大 Latency | 同上取最小、最大值 | 同上 |
| P95 Latency | 將成功筆數的 latency 由小到大排序，取第 `ceil(0.95 × n) − 1` 筆 | 同上 |
| Throughput | `成功數 ÷ (t_joined − t_start)`，單位 req/s | barrier 放行，到所有 thread `join` 完成（另外印出「放行 → 最後回應收到」作為參考） |

> SPEC 要求加分統計「標明計時範圍」，所以輸出裡要印出計時範圍的說明（見 §5.6）。

### 5.5 正確性驗證

| 檢查 | 方法 | 預期（全新 Server、只跑這次壓測） |
|------|------|----------------------------------|
| 號碼唯一 | 把成功筆數的 `ticket_no` 排序，檢查相鄰是否相等 | 重複數 = 0 |
| 號碼連續 | 排序後第一個是 1、最後一個是成功數、沒有缺號 | 1..N 全部都有 |
| 等待人數 | 壓測後送 `OP_QUERY`，看 `waiting` | `waiting` = 成功數（例如 100） |
| 累計請求數 | 壓測取號後先送 `OP_STATS`，再送 `OP_QUERY` | 全部 N 個取號成功時，`OP_STATS` 回應應為 N+1；`OP_STATS` 本身計入請求數，後續 `OP_QUERY` 不影響已取得的統計快照 |

壓測程式以成功取號數 `ok` 計算預期值 `ok + 1`，並將實際值與預期值比較。只有在全新 Server、沒有其他 Client 同時送請求且所有 N 個 TAKE 成功時，N=100 才會得到 101。

### 5.6 輸出範例

```
===== Stress Test Result =====
Server            : 127.0.0.1:9000
Threads (N)       : 100
Connected         : 100 / 100
Success / Failed  : 100 / 0   (connect fail 0, I/O fail 0, status != OK 0)

--- Latency (send_request → recv_reply 完成，不含 connect) ---
Avg               : 2.41 ms
Min / Max         : 0.31 / 15.80 ms
P95               : 6.20 ms

--- Throughput (barrier 放行 → 所有 thread join 完成) ---
Elapsed           : 0.028 s
Throughput        : 3571.4 req/s
(參考：放行 -> 最後回應收到 0.0279 s，3584.2 req/s)

--- Correctness ---
Duplicate tickets : 0        PASS
Ticket range      : 1..100   PASS (no gap)
QUERY waiting     : 100      PASS
STATS total_req   : 101      PASS (expect 101)

RESULT: PASS
```

### 5.7 選用：CSV 輸出

有第 4 個參數時，把每筆結果寫成 CSV，方便在試算表做延遲分布圖放進報告：

```
id,connected,rc,status,ticket_no,latency_ms
0,1,0,0,57,2.134
1,1,0,0,12,1.876
...
```

---

## 6. 錯誤封包測試：選用，尚未實作

目前專案沒有 `fault_test.c`，以下為後續可選的測試規劃，不代表已完成或可直接執行。

SPEC 的驗收項目要求「測試 CRC 錯誤、截斷、逾時、斷線後仍可服務」。A 的 `send_request()` 一定會送出正確的封包，所以需要一支小工具**自己組出錯誤的封包**。

新增此工具前需先確認協定函式及 Makefile 整合方式。錯誤封包測試不得被描述成目前已完成的功能。

| 案例 | 送出的內容 | 預期 Server 行為（依 SPEC §2） |
|------|------------|-------------------------------|
| F1 CRC 錯誤 | 正常的 `OP_TAKE` 封包，把 CRC 的某個 bit 反轉 | 回 `status=3 (BAD_CRC)` 後關閉；**排隊狀態不變** |
| F2 未知 OpCode | opcode = 99，CRC 正確 | 回 `status=2 (BAD_OPCODE)` 後關閉 |
| F3 長度錯誤（安全範圍） | body_len = 4，附 4 bytes Body，CRC 正確 | 回 `status=4 (BAD_LENGTH)` 後關閉 |
| F4 長度過大 | body_len = 100000 | **不回應**，直接關閉連線 |
| F5 截斷封包 | 只送 5 bytes Header 後停住 | Server 5 秒逾時後關閉連線 |
| F6 中途斷線 | 連上後立刻 `close`，什麼都不送 | Server 不受影響 |
| F7 仍可服務 | 以上全部做完後，正常送一次 `OP_TAKE` | 成功拿到號碼 |

F1 的「排隊狀態不變」驗證方式：F1 前後各送一次 `OP_QUERY`，比較兩次的 `waiting` 是否相同。

輸出範例：

```
[F1] bad CRC        : got status=3, connection closed   PASS
[F2] bad opcode     : got status=2                       PASS
[F4] oversized len  : connection closed, no reply        PASS
[F5] truncated      : closed by server after 5.0 s       PASS
[F7] still serving  : ticket #8                          PASS
```

---

## 7. 檔案結構與建置

### 7.1 檔案

```
client/
└── client.c        正常 Client（§4）

tests/
└── test_stress.c   壓力測試（§5）
```

兩個 `.c` 各自有 `main()`，分別產生 `bin/client` 與 `bin/stress_test`。壓測程式使用 `tests/test_stress.c`，不是 `client/stress_test.c`。

### 7.2 依賴

| 依賴 | 來源 |
|------|------|
| `common/protocol.h` | A 提供；Client 和壓測程式引用 |
| `lib/libcommon.a` | A 的共用協定程式，由根目錄 Makefile 建置 |
| `-pthread` | 系統 |
| **不需要** `libqueue.a`、`-lrt` | — |

目前專案目錄尚缺 `common/protocol.h` 與 `common/` 原始碼，因此完整 `make` 會在編譯 Server／Client／壓測程式時失敗；待 A 合入後再驗證。

### 7.3 根目錄 Makefile

根目錄 Makefile 建置 `bin/client`、`bin/stress_test`、`bin/server` 與 `lib/libcommon.a`；Queue 測試另由 `queue/queue.mk` 建置。D 的程式需連結共用協定函式庫及 `-pthread`。

### 7.4 編譯參數相容性

A 規定 `-std=c11 -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE`，C 使用 `-D_GNU_SOURCE`。Client 程式使用根目錄 Makefile 的 C11／POSIX 編譯參數。因目前缺少 A 的共用協定檔，尚未能以完整專案建置驗證零警告：
- 只使用 POSIX 2008 範圍內的函式（`pthread_barrier_*`、`clock_gettime`、`nanosleep`、`getaddrinfo`）。
- 不使用 GNU 專屬的函式。

---

## 8. 整合測試計畫

執行整合測試前須先合入 A 的 `common/` 協定程式並讓完整 `make` 成功。每項完成後再保存真實輸出與截圖；未執行的項目不得標示為 PASS。

| # | 測試 | 方法 | 預期結果 | 截圖重點 |
|---|------|------|----------|----------|
| T1 | 建置 | A 合入 `common/` 後，在專案根目錄執行 `make` | 產出 `bin/server`、`bin/client`、`bin/stress_test`、`lib/libcommon.a`，無錯誤；目前因缺少 `common/protocol.h` 尚無法通過 | `make` 的輸出 |
| T2 | 正常取號與查詢 | 開兩個 `client ... customer`，各取號一次，再查詢 | 號碼 #1、#2；查詢結果正確 | 兩個終端機畫面 |
| T3 | 叫號與空佇列 | 用 `client ... staff` 叫號 3 次（只有 2 人排隊） | 依序叫到 #1、#2，第 3 次顯示「目前沒有客人在排隊」 | 叫號畫面 |
| T4 | 背景查詢 thread | 顧客端取號後，店員端連續叫號 | 客人端自動出現 `[通知]`，最後出現「輪到您了」 | 客人端畫面 |
| T5 | **100 併發（驗收核心）** | 重新啟動 Server 後執行 `stress_test ... 100` | Connected 100、重複 0、號碼 1..100、waiting 100、`STATS total_req=101` | 完整輸出 |
| T6 | 加大壓力 | 每次重新啟動 Server 後，分別跑 200、500、1000 | 在佇列容量內測試；記錄 latency 和 throughput 的變化 | 輸出，並整理成表格或圖 |
| T7 | 多行程證明 | T6 進行中另開終端機執行 `ps -ef \| grep server` | 看到 master 和多個 child | `ps` 輸出 |
| T8 | 共享記憶體證明 | Server 執行中檢查 `/dev/shm/restaurant_queue` | POSIX 共享記憶體物件存在 | `ls -l /dev/shm/restaurant_queue` 輸出 |
| T9 | 錯誤封包（選用） | 若後續實作 §6 的 fault test，再執行 F1–F7 | 目前尚無 `fault_test`，此項待實作後才能驗證 | 完整輸出 |
| T10 | Server 未啟動 | Server 關閉時執行 `client` 和 `stress_test` | 顯示無法連線，不會當掉 | 錯誤訊息 |
| T11 | Server 中途關閉 | 客人端背景查詢中，關掉 Server 再重啟 | 背景 thread 顯示失去連線，重啟後恢復 | 客人端畫面 |
| T12 | 安全關閉 | 對 Server 按 Ctrl+C，接著執行 `ps` 和 `ls /dev/shm` | 所有 child 結束、共享記憶體已釋放 | 前後對照 |
| T13 | 無鎖對照（加分） | 執行 `make -f queue/queue.mk queue-test-nolock` | Queue 模組對照測試可能出現重複號碼；這不是透過 Server 的壓測 | 測試輸出 |

T12 主要是 B 的項目、T13 主要是 C 的 Queue 模組項目；D 可協助集中記錄結果。

### 8.1 效能數據整理格式（給報告與 PPT）

| N | Connected | Success | Avg (ms) | P95 (ms) | Max (ms) | Throughput (req/s) | Duplicates |
|---|-----------|---------|----------|----------|----------|--------------------|------------|
| 100 | | | | | | | |
| 200 | | | | | | | |
| 500 | | | | | | | |
| 1000 | | | | | | | |

註明測試環境：作業系統（WSL 或原生 Ubuntu）、CPU 核心數、gcc 版本。

---

## 9. 目前整合決策與測試注意事項

| 項目 | 目前決策／狀態 | 對 D 測試的影響 |
|------|-----------------|----------------|
| 請求統計 | 每個通過協定驗證並進入 Queue 的網路請求都計數，包含 `OP_STATS`、`OP_QUERY`、未知 OpCode 及空佇列叫號；`OP_STATS` 回傳自身計入後的快照 | 全新 Server 上 N 個 TAKE 成功後，先送 `OP_STATS` 預期 `total_requests=N+1` |
| 共享記憶體 | C 使用 POSIX `shm_open`，名稱為 `/restaurant_queue`，Linux 下可在 `/dev/shm/restaurant_queue` 看到 | T8、T12 使用 `/dev/shm` 檢查，不使用 SysV `ipcs` 判斷 |
| Queue 容量 | 同時等待容量為 4096 | 壓測若要求所有取號成功，N 必須不超過容量，且不可有其他請求改變狀態 |
| Server 模型 | 每條連線由 Server `fork()` 一個 Worker 處理一個請求；不是 prefork | T7 應可觀察 master 與短命 child；壓測太短時可能需較大的 N 才容易觀察 |
| 顧客／店員身分 | 目前只有 Client 選單分流；Server 不做身分驗證 | 不可將店員模式描述為伺服器端權限控管 |
| 錯誤封包工具 | 專案目前沒有 `fault_test.c` | §6、T9 為選用待辦，不列入已完成項目 |
| 協定整合 | 目前工作目錄尚缺 `common/protocol.h` 和共用協定來源 | 完整建置與網路端到端測試需待 A 合入後執行 |
| 多 Server | `queue_shm_create()` 會先 unlink 同名共享記憶體 | 測試時只啟動一個 Server；避免第二個 Server 造成兩份獨立 Queue 狀態 |

---

## 10. 目前完成狀態

| 項目 | 狀態 |
|------|------|
| 正常 Client 的顧客／店員選單與背景查詢 | 程式已在 `client/client.c`；尚待完整協定整合後做網路端到端驗證 |
| 多執行緒壓測、延遲／Throughput 統計、CSV | 程式已在 `tests/test_stress.c`；尚待完整協定整合後執行 Server 壓測 |
| Queue 模組單元測試 | 可獨立執行 `make -f queue/queue.mk queue-test`；不等於 Client／Server 整合測試 |
| 完整建置與端到端測試 | 待 A 合入 `common/` 協定檔及實作 |
| 錯誤封包測試與測試截圖 | 尚未完成；fault test 為選用項目 |

---

## 11. D 組驗收檢查清單

- [x] `client/client.c`：身分選擇、顧客與店員選單、錯誤訊息、背景 thread、正常離開（程式已實作，端到端待驗證）
- [x] `tests/test_stress.c`：先連線再 barrier、Latency／P95／Throughput、唯一性和連續性檢查（程式已實作，端到端待驗證）
- [ ] A 的共用協定合入後，完整 `make` 成功且無編譯警告
- [ ] Server 未啟動、中途關閉時 Client／壓測錯誤處理正常
- [ ] 100、200、500、1000 的壓測數據
- [ ] 已執行測試的截圖與環境資訊
- [ ] 選用：實作並驗證錯誤封包測試