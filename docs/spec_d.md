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
| 異常測試（`tests/test_server_faults.c`） | 驗證錯誤封包、逾時與斷線處理，並確認 Server 仍可正常取號（見 §6） |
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

`common/protocol.h` 提供 `QueueReply`、OpCode 和狀態碼。`common/` 已合入，Client 和測試程式由根目錄 Makefile 連結 `libcommon.a`。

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
| 顧客 | `E` 取號、`R` 查詢、`Q` 離開。取號後背景 thread 自動通知 |
| 店員 | `E` 叫下一位、`R` 查詢、`S` 查看伺服器統計、`Q` 離開 |

> 身分只是**介面上的分流**，只顯示該身分可用的功能。依 SPEC §2，CALL_NEXT **不實作身分驗證**，Server 不會檢查請求來自顧客或店員。報告中不可稱為「權限控管」。

### 4.2 共用的單次請求函式

Client 的單次操作都透過此函式（`static`；壓測程式另有自己的同名 helper）：

```c
static int do_request(uint16_t opcode, QueueReply *out);
```

流程：
1. 建立 socket，並透過 `setsockopt` 設定 5 秒收送逾時。
2. `connect()`。若無法連線，回傳 `-10`。
3. `send_request(fd, opcode)`；失敗就關閉並回傳該錯誤碼。
4. `recv_reply(fd, &op, out)`；失敗就關閉並回傳該錯誤碼（逾時會以 -1 回來）。
5. 檢查 `op == opcode`，不符回傳 `-11`。
6. `close(fd)`，回傳 0。

> 注意：`do_request` 回傳 0 只代表**封包收送成功**，業務結果還要看 `out->status`（例如叫號時可能是 `ST_EMPTY`）。

### 4.3 選單與顯示

啟動時會先送一次 `OP_QUERY` 確認 Server 可回應。成功後顯示目前叫號和等待人數。未指定身分時會看到下列選單。每次輸入字母後按 Enter，大小寫皆可。

```
Please select a role:
[C] Customer
[S] Staff
[Q] Quit
>
```

顧客選單：
```
===== Restaurant Queue System (Customer) =====
[E] Take a number
[R] Refresh queue status
[Q] Quit
>
```

店員選單：
```
===== Restaurant Queue System (Staff) =====
[E] Call the next guest
[R] Refresh queue status
[S] View server statistics
[Q] Quit
>
```

| 功能 | 送出 | 成功時顯示 |
|------|------|------------|
| 取號（顧客） | `OP_TAKE` | 顯示 `Your ticket: #37` 與前方人數，並啟動背景查詢 thread |
| 查詢（顧客、店員） | `OP_QUERY` | 顯示目前叫號和等待人數。已取號的顧客另可看到前方人數或輪到自己的提示 |
| 叫號（店員） | `OP_CALL` | 顯示叫到的號碼和剩餘人數。`ST_EMPTY` 顯示沒有顧客等待 |
| 統計（店員） | `OP_STATS` | 顯示 `Server request total`、目前叫號和等待人數 |
| `Q` 離開 | — | 停止背景 thread 後結束 |

同一個顧客端若已有尚未叫到的號碼，再按 `E` 會先查詢。仍在排隊時只顯示原號碼和前方人數，叫到後才允許再次取號。

**「前面還有幾人」的算法**（Request 沒有 Body，只能由 Client 計算）：

```c
if (ticket_no == 0)              /* 尚未取號 */          → 不顯示
else if (ticket_no <= current)   /* 已叫過 */            → "已輪到您"
else                             ahead = ticket_no - current - 1;
```

和 C 的 `queue_query` 中 `ahead = ticket_no - current_called - 1` 的公式相同。因為本系統不做取消排隊，這個算法一定正確。

啟動時無法連線或查詢失敗，Client 顯示錯誤並退出。進入選單後的操作失敗會回到選單，背景查詢在連線中斷時會重試。

### 4.4 背景查詢 thread

SPEC 允許「正常模式在選單之外，以背景 thread 定期查詢狀態（獨立 TCP socket）」。這也是 Client 端**系統內 multi-thread** 的展示點。

| 項目 | 規格 |
|------|------|
| 啟動時機 | 取號成功後啟動；若 thread 已執行就沿用，若已結束則 join 後重新啟動 |
| 工作 | 約每 3 秒呼叫一次 `do_request(OP_QUERY, &reply)`，每次建立一條新連線 |
| 顯示 | 叫號狀態有變化時顯示 `[Notification]` 與前方人數 |
| 輪到時 | `current >= ticket_no` 時顯示 `It's your turn!` 並結束該 thread |
| Server 斷線 | 連線中斷時通知一次並持續重試。下次查詢成功時顯示 `Reconnected` |
| 停止 | 主 thread 收到 `Q` 或 EOF 時設定 `g_stop = true`，再 `pthread_join` |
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
- **barrier 數量是 N+1**（N 個 worker 加上主 thread）。目前主 thread 在 barrier 返回後才記錄 `t_start`，部分 Worker 可能已先送出請求。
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
| P95 Latency | 將 `n` 筆成功請求的延遲由小到大排序，取索引 `ceil(0.95 × n) − 1`，索引從 0 開始 | 同上 |
| Throughput | `成功數 ÷ (t_joined − t_start)`，單位 req/s | 主 thread 從 barrier 返回後開始計時，到全部 thread `join` 完成。另印到最後一筆成功回應的時間作參考 |

> 目前的吞吐量採用近似起點。主 thread 若較晚從 barrier 返回，計時區間會偏短，吞吐量可能偏高。引用數字時請註明實際計時方式。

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

## 6. 異常測試

根目錄執行 `make` 後，先啟動本機 Server，再於另一個終端機執行 `./bin/test_server_faults 127.0.0.1 9000`。測試由 `tests/test_server_faults.c` 實作，完成後會顯示 `RESULT: PASS` 或 `RESULT: FAIL`。它包含正常查詢與取號，若接著要壓測，請先重啟 Server。

輸出分成「Bad packets」（F1–F3）、「Truncation & timeout」（F4–F6）和「Post-fault check」（F7）。F7 在所有異常案例結束後送出正常取號請求，確認 Server 仍可發號。安全關閉另在 Server 終端機按 `Ctrl+C` 驗證，觀察行程是否退出及共享記憶體是否釋放。

| 案例 | 送出的內容 | 預期 Server 行為（依 SPEC §2） |
|------|------------|-------------------------------|
| F1 CRC 錯誤 | 正常的 `OP_TAKE` 封包，把 CRC 的某個 bit 反轉 | 回 `status=3 (BAD_CRC)` 後關閉；**排隊狀態不變** |
| F2 未知 OpCode | opcode = 99，CRC 正確 | 回 `status=2 (BAD_OPCODE)` 後關閉 |
| F3 長度錯誤（安全範圍） | body_len = 4，附 4 bytes Body，CRC 正確 | 回 `status=4 (BAD_LENGTH)` 後關閉 |
| F4 長度過大 | body_len = 100000 | **不回應**，直接關閉連線 |
| F5 不完整標頭 | 標頭未收完整，Client 保持連線 | Server 的接收逾時設為 5 秒，逾時後關閉連線 |
| F6 中途斷線 | 連上後立刻 `close`，什麼都不送 | Server 不受影響 |
| F7 仍可服務 | 以上全部做完後，正常送一次 `OP_TAKE` | 成功拿到號碼 |

F1 前後各送一次 `OP_QUERY`，比較 `current` 和 `waiting` 是否相同。F2 驗證回傳 `BAD_OPCODE`，未知指令仍計入累計請求數。

輸出範例節錄

```
=== Bad packets ===
[F1] bad CRC: status=3 (BAD_CRC), opcode=1                        PASS
[F2] unknown opcode 99: status=2 (BAD_OPCODE), opcode=99          PASS

=== Truncation & timeout ===
[F5] 5-byte truncated header: EOF after 5.41 s                  PASS

=== Post-fault check ===
[F7] valid TAKE after faults: status=0 (OK), ticket #1            PASS

RESULT: PASS
```

---

## 7. 檔案結構與建置

### 7.1 檔案

```
client/
└── client.c        正常 Client（§4）

tests/
├── test_stress.c   壓力測試（§5）
└── test_server_faults.c    異常測試（§6）
```

三個 `.c` 各自有 `main()`，分別產生 `bin/client`、`bin/stress_test` 與 `bin/test_server_faults`。

### 7.2 依賴

| 依賴 | 來源 |
|------|------|
| `common/protocol.h` | A 提供，Client 和測試程式引用 |
| `lib/libcommon.a` | A 的共用協定程式，由根目錄 Makefile 建置 |
| `-pthread` | 系統 |
| `-lrt` | 目前根目錄 Makefile 的 `bin/test_server_faults` 連結選項 |

### 7.3 根目錄 Makefile

根目錄 Makefile 建置 `bin/client`、`bin/stress_test`、`bin/test_server_faults`、`bin/server` 與 `lib/libcommon.a`。協定單元測試使用 `make common-test`，Queue 測試由 `queue/queue.mk` 建置。

### 7.4 編譯參數相容性

Client 和測試程式使用根目錄 Makefile 的 `-std=c11 -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE` 選項。`main` 已在 Ubuntu 使用 GCC 15.2 加上 `-Werror` 完整建置。

---

## 8. 整合測試計畫

在專案根目錄執行 `make` 後，再執行下列整合測試。每項完成後保存實際輸出與截圖。

| # | 測試 | 方法 | 預期結果 | 截圖重點 |
|---|------|------|----------|----------|
| T1 | 建置 | 在專案根目錄執行 `make` | 產出 `bin/server`、`bin/client`、`bin/stress_test`、`bin/test_server_faults` 與 `lib/libcommon.a` | `make` 的輸出 |
| T2 | 正常取號與查詢 | 開兩個 `client ... customer`，各取號一次，再查詢 | 號碼 #1、#2；查詢結果正確 | 兩個終端機畫面 |
| T3 | 叫號與空佇列 | 用 `client ... staff` 叫號 3 次（只有 2 人排隊） | 依序叫到 #1、#2，第 3 次顯示無人排隊 | 叫號畫面 |
| T4 | 背景查詢 thread | 顧客端取號後，店員端連續叫號 | 顧客端自動出現 `[Notification]`，叫到時顯示 `It's your turn!` | 顧客端畫面 |
| T5 | **100 併發（驗收核心）** | 重新啟動 Server 後執行 `stress_test ... 100` | Connected 100、重複 0、號碼 1..100、waiting 100、`STATS total_req=101` | 完整輸出 |
| T6 | 加大壓力 | 每次重新啟動 Server 後，分別跑 200、500、1000 | 在佇列容量內測試；記錄 latency 和 throughput 的變化 | 輸出，並整理成表格或圖 |
| T7 | 多行程證明 | T6 進行中另開終端機執行 `ps -ef \| grep server` | 看到 master 和多個 child | `ps` 輸出 |
| T8 | 共享記憶體證明 | Server 執行中檢查 `/dev/shm/restaurant_queue` | POSIX 共享記憶體物件存在 | `ls -l /dev/shm/restaurant_queue` 輸出 |
| T9 | 異常測試 | 對執行中的本機 Server 執行 `./bin/test_server_faults 127.0.0.1 9000` | F1–F7 通過，Server 在錯誤封包之後仍可取號 | 完整輸出 |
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
| 異常測試工具 | `tests/test_server_faults.c` 已合入並通過 F1–F7 | 測試會取一張票，下一輪壓測須重啟 Server |
| 協定整合 | A 的 `common/` 已合入 | `make` 可建置全部程式，`make common-test` 可驗證共用協定 |
| 多 Server | `queue_shm_create()` 會先 unlink 同名共享記憶體 | 測試時只啟動一個 Server；避免第二個 Server 造成兩份獨立 Queue 狀態 |

---

## 10. 目前完成狀態

| 項目 | 狀態 |
|------|------|
| 正常 Client 的顧客／店員選單與背景查詢 | 取號、查詢、叫號、空佇列、統計與背景通知已在 Ubuntu 驗證 |
| 多執行緒壓測與 CSV | 100 條連線、0 重複、等待 100 位、`GET_STATS=101`，CSV 含 100 筆結果 |
| Queue 模組單元測試 | `make -f queue/queue.mk queue-test` 已通過 |
| 完整建置與協定測試 | `make` 加 `-Werror` 及 `make common-test` 已通過 |
| 異常測試與安全關閉 | `test_server_faults` 的 F1–F7 已通過。`SIGINT` 後 Server 正常結束並釋放共享記憶體 |

上述結果於 2026/12/14 在 Ubuntu 驗證，測試版本為 `main`（`17dd975`）。

---

## 11. D 組驗收檢查清單

- [x] 驗證顧客與店員的角色選單、取號、叫號、查詢和背景通知
- [x] 驗證 100 條連線壓測、號碼唯一性和 CSV 匯出
- [x] 完整建置、協定和 Queue 單元測試通過
- [x] Client 在 Server 未啟動時顯示錯誤並退出
- [x] `test_server_faults` 及 `SIGINT` 後共享記憶體釋放通過
- [ ] Client 正在排隊時 Server 中途關閉再重啟的情境仍待驗證
- [ ] 補跑 200、500、1000 條連線的壓測並整理效能數據
- [ ] 整理已驗證項目的測試環境和截圖
