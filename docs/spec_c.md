# 排隊與 IPC 模組規格書（C 組）

> 專題：高併發主從式網路服務系統 — 餐廳排隊系統
> 模組負責：C｜排隊邏輯、Shared Memory、Lock
> 執行環境：Ubuntu（Linux），C 語言（C11），gcc

---

## 1. 模組範圍

### 1.1 本模組負責

| 項目 | 說明 |
|------|------|
| 排隊邏輯 | 取號、查詢、叫號三個業務操作的資料處理 |
| Shared Memory | 建立／映射／釋放共享記憶體，讓所有 Worker 行程共用同一份排隊資料 |
| Lock | 確保多個行程同時存取時資料一致（**不會有兩位客人拿到相同號碼**） |
| 統計資料 | 在共享記憶體中統計總請求數、各 Worker 處理數、平均等待時間等 |

本模組只提供一組 **C API**（`queue.h`），由 B 的 Worker 收到封包、A 的協定層解析後呼叫。本模組**不碰 Socket、不印網路封包、不處理訊號**。

### 1.2 在系統中的位置

```
 Client Thread A/B/C ──TCP/自訂協定──▶ Worker 1..N（B）
                                        │ 解析封包（A 的函式庫）
                                        ▼
                               queue_process_request() ◀── 本模組 API
                               （內部執行取號／查詢／叫號／統計）
                                        │
                                        ▼
                     ┌──── POSIX Shared Memory "/restaurant_queue" ────┐
                     │ pthread_mutex（PROCESS_SHARED + ROBUST）         │
                     │ next_ticket / current_called / ring[] / stats   │
                     └─────────────────────────────────────────────────┘
```

---

## 2. 技術選型

| 決策 | 選擇 | 理由 |
|------|------|------|
| Shared Memory API | **POSIX `shm_open` + `ftruncate` + `mmap`** | API 較現代；物件出現在 `/dev/shm/restaurant_queue`，可用 `ls /dev/shm` 截圖證明 Ctrl+C 後已釋放 |
| Lock | **`pthread_mutex_t`，屬性 `PTHREAD_PROCESS_SHARED` + `PTHREAD_MUTEX_ROBUST`**，放在共享記憶體內 | 跨行程可用；Worker 持鎖時當掉，下一個拿鎖的行程會收到 `EOWNERDEAD`，可修復狀態後繼續，不會死鎖（容錯亮點） |
| 排隊資料結構 | **環狀佇列（ring buffer）**，固定容量 | 每張號碼牌記錄號碼與取號時間，可算出「前面還有幾人」與「實際等待時間」 |
| 時間來源 | `clock_gettime(CLOCK_MONOTONIC)` | 全系統共用的單調時鐘，跨行程比較有效，不受系統時間調整影響 |

連結時需要 `-pthread -lrt`（較新的 glibc 已內建 `shm_open`，加上 `-lrt` 也無害）。

---

## 3. 共享記憶體資料結構

### 3.1 常數

```c
#define QUEUE_SHM_NAME     "/restaurant_queue"
#define QUEUE_CAPACITY     4096      /* 環狀佇列容量（同時等待的最大人數） */
#define QUEUE_MAX_WORKERS  64        /* Worker 統計欄位數 */
#define QUEUE_MAGIC        0x51554555u  /* "QUEU"，檢查記憶體是否已初始化 */
```

> 容量是 ring buffer 本身就會有的上限，不是額外的「客滿」功能。4096 遠大於 100 個連線的壓力測試需求；佇列滿時取號會回傳 `QUEUE_ERR_FULL`。

### 3.2 結構定義

```c
typedef struct {
    uint32_t ticket_no;      /* 號碼（從 1 開始） */
    uint32_t taken_by;       /* 由哪個 worker 發出 */
    int64_t  take_time_ns;   /* 取號時間（CLOCK_MONOTONIC，奈秒） */
} queue_ticket_t;

typedef struct {
    uint64_t total_requests;                 /* 累計請求數，包含網路統計與業務錯誤 */
    uint64_t take_count;                     /* 成功取號次數 */
    uint64_t query_count;                    /* 查詢次數 */
    uint64_t call_count;                     /* 成功叫號次數 */
    uint64_t rejected_full;                  /* 佇列滿而拒絕的取號次數 */
    uint64_t call_empty;                     /* 叫號時無人等待的次數 */
    uint64_t lock_recoveries;                /* 從 EOWNERDEAD 復原的次數 */
    int64_t  total_wait_ns;                  /* 所有已叫號客人的等待時間總和 */
    int64_t  max_wait_ns;                    /* 最長等待時間 */
    int64_t  uptime_ns;                      /* queue_get_stats 時填入：建立至今經過時間 */
    uint64_t per_worker[QUEUE_MAX_WORKERS];  /* Worker 分組後的請求數 */
} queue_stats_t;

typedef struct {
    uint32_t        magic;
    uint32_t        capacity;
    pthread_mutex_t lock;

    /* ===== 排隊狀態（唯一真實來源，受 lock 保護） ===== */
    uint32_t        next_ticket;     /* 下一張要發的號碼，初始 1 */
    uint32_t        current_called;  /* 最後叫到的號碼，初始 0 = 尚未叫號 */

    queue_ticket_t  ring[QUEUE_CAPACITY];
    queue_stats_t   stats;
    int64_t         start_time_ns;   /* 建立時間，可用來算 server 端 throughput */
} queue_shm_t;
```

約 64 KB + 統計資料，大小不是問題。

### 3.3 環狀佇列的定址方式

不另外維護 `head` 和 `tail`，直接用號碼定位：

```
號碼 n 存放在 ring[n % QUEUE_CAPACITY]

等待中的號碼   = (current_called, next_ticket) 開區間
               = current_called+1 ... next_ticket-1
等待人數       = next_ticket - 1 - current_called
佇列滿         ⇔ 等待人數 == QUEUE_CAPACITY
佇列空         ⇔ 等待人數 == 0
```

這樣設計的好處：**整個佇列狀態只由 `next_ticket` 和 `current_called` 兩個整數決定**。資料不會有矛盾，Lock 復原時也不需要複雜修補（見 §5.3）。

**不變式（Invariant）**：`0 ≤ current_called < next_ticket`，且 `next_ticket - 1 - current_called ≤ QUEUE_CAPACITY`。

> `next_ticket` 達 `UINT32_MAX` 時，取號會回傳 `QUEUE_ERR_LIMIT`，避免遞增後回到 0。網路請求的累計數達 `UINT32_MAX` 時也會拒絕下一個請求。

---

## 4. API 規格（`queue.h`）

### 4.1 回傳碼

```c
typedef enum {
    QUEUE_OK            =  0,
    QUEUE_ERR_FULL      = -1,  /* 佇列已滿，無法取號 */
    QUEUE_ERR_EMPTY     = -2,  /* 無人等待，無法叫號 */
    QUEUE_ERR_INVALID   = -3,  /* 參數錯誤（NULL 指標、worker_id 超出範圍） */
    QUEUE_ERR_NOT_INIT  = -4,  /* 尚未 create/attach，或 magic 不符 */
    QUEUE_ERR_SYS       = -5,  /* 系統呼叫失敗（shm_open、mmap…），細節看 errno */
    QUEUE_ERR_LOCK      = -6,  /* mutex 已不可復原（ENOTRECOVERABLE） */
    QUEUE_ERR_LIMIT     = -7,  /* 號碼或網路回應的請求計數已達 uint32 上限 */
} queue_err_t;

const char *queue_strerror(int err);
```

### 4.2 生命週期

| 函式 | 呼叫者／時機 | 行為 |
|------|-------------|------|
| `int queue_shm_create(void);` | **Master**，在 fork Worker **之前**呼叫一次 | 先 `shm_unlink`（清掉上次異常結束遺留的物件），再 `shm_open(O_CREAT\|O_EXCL\|O_RDWR, 0600)`、`ftruncate`、`mmap(MAP_SHARED)`；初始化 mutex 屬性與計數器，最後寫入 `magic` |
| `int queue_shm_attach(void);` | 獨立的行程（例如監看工具）才需要 | `shm_open(O_RDWR)` + `mmap`，並檢查 `magic`。**fork 出來的 Worker 會繼承映射，不需要呼叫** |
| `void queue_shm_detach(void);` | attach 過的行程結束前呼叫 | `munmap`。不會刪除共享記憶體 |
| `int queue_shm_destroy(void);` | **Master**，在 SIGINT 安全關閉流程中，**確認所有 Worker 都 `waitpid` 結束之後**呼叫 | `pthread_mutex_destroy` → `munmap` → `shm_unlink`。可重複呼叫（第二次直接回傳 OK）。**若呼叫者不是建立共享記憶體的行程（例如 Worker），只會 detach，不會刪除**（以 pid 判斷，防止誤刪） |

### 4.3 業務操作

所有業務函式的 `worker_id` 範圍是 `[0, QUEUE_MAX_WORKERS)`，只用於分欄統計。Server 採「每條連線 fork 一個 child」，沒有固定編號的 Worker，因此 **worker_id 由 Worker 以 `getpid() % QUEUE_MAX_WORKERS` 取得**。不同行程可能落在同一欄位，這不影響正確性，也不限制同時連線數。

Server 實際只呼叫 **(5) `queue_process_request`**。(1)～(4) 是個別操作的 API，供測試程式、監看工具及模組內部使用。

#### (1) 取號 `queue_take_ticket`

```c
typedef struct {
    uint32_t ticket_no;      /* 拿到的號碼 */
    uint32_t waiting_ahead;  /* 前面還有幾人 */
} queue_take_result_t;

int queue_take_ticket(int worker_id, queue_take_result_t *out);
```

流程（全部在 lock 內）：
1. `total_requests++`、`per_worker[worker_id]++`
2. 若等待人數 == `QUEUE_CAPACITY`，就 `rejected_full++`，回傳 `QUEUE_ERR_FULL`
3. `n = next_ticket`，寫入 `ring[n % CAP] = { n, worker_id, now }`
4. **最後**才 `next_ticket++`（提交點，見 §5.3）
5. `take_count++`；`out->ticket_no = n`，`out->waiting_ahead = n - 1 - current_called`

#### (2) 查詢 `queue_query`

```c
typedef enum {
    TICKET_NONE = 0,     /* 沒有指定號碼（ticket_no == 0，只查整體狀態） */
    TICKET_WAITING,      /* 等待中 */
    TICKET_CALLED,       /* 已叫過 */
    TICKET_NOT_ISSUED,   /* 尚未發出此號碼 */
} queue_ticket_state_t;

typedef struct {
    uint32_t current_called;     /* 目前叫到幾號（0 = 尚未開始叫號） */
    uint32_t last_issued;        /* 最後發出的號碼 = next_ticket - 1 */
    uint32_t waiting_count;      /* 目前等待人數 */
    queue_ticket_state_t state;  /* 指定號碼的狀態 */
    uint32_t ahead;              /* 指定號碼前面還有幾人（僅 WAITING 有意義） */
} queue_status_t;

int queue_query(int worker_id, uint32_t ticket_no, queue_status_t *out);
```

- `ticket_no == 0`：只回傳整體狀態，`state = TICKET_NONE`
- `ticket_no <= current_called`：`TICKET_CALLED`
- `current_called < ticket_no < next_ticket`：`TICKET_WAITING`，`ahead = ticket_no - current_called - 1`
- `ticket_no >= next_ticket`：`TICKET_NOT_ISSUED`
- 統計：`total_requests++`、`per_worker[worker_id]++`、`query_count++`

查詢雖然只讀資料，**仍然要加鎖**，確保 `current_called`、`next_ticket` 是同一時間點的快照。

#### (3) 叫號 `queue_call_next`

```c
typedef struct {
    uint32_t ticket_no;      /* 叫到的號碼 */
    uint32_t remaining;      /* 叫號後還有幾人等待 */
    int64_t  waited_ns;      /* 這位客人實際等了多久 */
} queue_call_result_t;

int queue_call_next(int worker_id, queue_call_result_t *out);
```

流程（全部在 lock 內）：
1. `total_requests++`、`per_worker[worker_id]++`
2. 若等待人數 == 0，就 `call_empty++`，回傳 `QUEUE_ERR_EMPTY`
3. `n = current_called + 1`；讀取 `ring[n % CAP]`，算出 `waited = now - take_time_ns`
4. **最後**才 `current_called = n`（提交點）
5. `call_count++`、`total_wait_ns += waited`，必要時更新 `max_wait_ns`

#### (4) 統計 `queue_get_stats`

```c
int queue_get_stats(queue_stats_t *out, queue_status_t *status /* 可為 NULL */);
```

在 lock 內把 `stats`（和目前的排隊狀態）整份複製出來，確保是一致的快照。**此函式本身**不計入 `total_requests`，供監看工具及測試使用。網路上的 `OP_STATS` 改走 (5) `queue_process_request`，**會**計入一次。

#### (5) Server 入口 `queue_process_request`

```c
typedef enum {
    QUEUE_REQUEST_UNKNOWN,   /* 未知 opcode */
    QUEUE_REQUEST_TAKE,
    QUEUE_REQUEST_QUERY,
    QUEUE_REQUEST_CALL,
    QUEUE_REQUEST_STATS
} queue_request_kind_t;

typedef struct {
    uint32_t ticket;          /* TAKE：新號碼；CALL：叫到的號碼；其他填 0 */
    uint32_t current;         /* 目前叫到幾號 */
    uint32_t waiting;         /* 目前等待人數 */
    uint32_t total_requests;  /* 含本次請求在內的累計請求數 */
} queue_request_result_t;

int queue_process_request(int worker_id, queue_request_kind_t kind,
                          queue_request_result_t *out);
```

Worker 收到**已通過 CRC 與長度驗證**的封包後，把 opcode 轉成 `queue_request_kind_t` 再呼叫此函式。流程全部在**同一次持鎖期間**完成，回應欄位因此來自同一份快照：

1. 若 `total_requests` 已達 `UINT32_MAX`，回傳 `QUEUE_ERR_LIMIT`，不做任何修改（網路回應只有 uint32 欄位）。
2. `total_requests++`、`per_worker[worker_id]++`。**每個請求都會計入一次**，包含 QUERY、STATS、未知指令及空隊列叫號。
3. 依 `kind` 執行：TAKE 走取號流程，QUERY 讓 `query_count++`，CALL 走叫號流程，STATS 不做其他事，UNKNOWN 回傳 `QUEUE_ERR_INVALID`。
4. 成功時複製 `ticket`、`current_called`、等待人數、`total_requests` 到 `out`，再解鎖。

因為 STATS 也計入，在剛啟動的 Server 上先送 100 個 TAKE、再送一個 STATS，會得到 `total_requests = 101`。CRC 或長度錯誤的封包不會進入此函式，所以不會改變任何計數。

### 4.4 與自訂協定的對應（A 的 `protocol.h` 已定義）

| Client 動作 | OpCode | `queue_request_kind_t` | 成功時回應的主要欄位 |
|-------------|--------|------------------------|----------------------|
| 客人取號 | `OP_TAKE` (1) | `QUEUE_REQUEST_TAKE` | ticket、current、waiting |
| 狀態查詢 | `OP_QUERY` (2) | `QUEUE_REQUEST_QUERY` | current、waiting |
| 店員叫號 | `OP_CALL` (3) | `QUEUE_REQUEST_CALL` | ticket、waiting |
| 查統計 | `OP_STATS` (4) | `QUEUE_REQUEST_STATS` | total_requests |

`worker.c` 將回傳碼轉為協定的 status：`QUEUE_OK` → `ST_OK`、`QUEUE_ERR_EMPTY` → `ST_EMPTY`、`QUEUE_ERR_INVALID` → `ST_BAD_OPCODE`，其餘錯誤（如 `QUEUE_ERR_FULL`、`QUEUE_ERR_LIMIT`）→ `ST_INTERNAL_ERROR`。

---

## 5. Lock 設計

### 5.1 初始化（在 `queue_shm_create` 中）

```c
pthread_mutexattr_t a;
pthread_mutexattr_init(&a);
pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED);  /* 跨行程 */
pthread_mutexattr_setrobust(&a, PTHREAD_MUTEX_ROBUST);     /* 持鎖者死掉可復原 */
pthread_mutex_init(&shm->lock, &a);
pthread_mutexattr_destroy(&a);
```

### 5.2 使用規則

1. **單一全域鎖**：所有存取 `next_ticket`、`current_called`、`ring[]`、`stats` 的地方都要持有 `shm->lock`。
2. **臨界區越短越好**：只做整數運算和記憶體複製。**持鎖期間不做 Socket I/O、不寫 log、不 `sleep`、不 `malloc`**。結果先複製到 `out`，解鎖後才由呼叫者送出回應或寫 log。
3. 所有加鎖都經過內部函式 `queue_lock()` 和 `queue_unlock()`，不直接呼叫 `pthread_mutex_lock`。
4. **不可在 signal handler 中呼叫任何 queue API**（`pthread_mutex_lock` 不是 async-signal-safe）。B 的 SIGINT handler 只設定旗標，由主迴圈負責收尾。

### 5.3 Robust 復原（容錯）

```c
static int queue_lock(void) {
    int rc = pthread_mutex_lock(&shm->lock);
    if (rc == EOWNERDEAD) {             /* 上一個持鎖的 Worker 當掉了 */
        queue_repair_locked();          /* 檢查並修復不變式 */
        shm->stats.lock_recoveries++;
        pthread_mutex_consistent(&shm->lock);
        return QUEUE_OK;
    }
    if (rc == ENOTRECOVERABLE) return QUEUE_ERR_LOCK;
    return rc == 0 ? QUEUE_OK : QUEUE_ERR_SYS;
}
```

**為什麼修復很簡單**：每個操作都是「先寫 ring 或讀資料 → 最後一步才更新計數器（提交點）」。Worker 如果在中途當掉：

- 還沒到提交點：計數器沒變，等同這個操作沒發生。寫到一半的 ring 槽位不在等待區間內，之後會被覆寫。
- 已過提交點：操作已完整生效。

因此排隊狀態永遠一致。`queue_repair_locked()` 只需要檢查不變式（`current_called < next_ticket` 且等待人數 ≤ 容量），萬一違反就把 `current_called` 夾回合法範圍。**統計數字可能少算一筆，這是可接受的誤差**，會寫在報告中說明。

---

## 6. 與 B（Server 核心）的整合約定

```c
/* master（server.c）：在第一次 fork 前建立 */
if (queue_shm_create() != QUEUE_OK) { /* 印出錯誤後結束 */ }
/* 之後每 accept 一條連線就 fork 一個 child；child 繼承 mmap */

/* worker（worker.c）：封包驗證通過後 */
int worker_id = (int)((unsigned long)getpid() % QUEUE_MAX_WORKERS);
queue_request_result_t result;
int rc = queue_process_request(worker_id, kind, &result);
/* 函式返回時已解鎖，再轉成 QueueReply 送出回應 */

/* SIGINT 安全關閉：停止 accept → waitpid 等全部 child 結束 → 釋放 */
queue_shm_destroy();                      /* shm_unlink，/dev/shm 中的物件消失 */
```

- Worker 結束時**不需要**呼叫 destroy，也不能呼叫，只有 Master 可以。
- Worker 被 SIGINT 中斷時，如果剛好持有鎖，也會由 robust mutex 機制處理。
- Server 如果被 `kill -9` 而沒有 unlink，下次 `queue_shm_create` 會先清掉舊物件再重建。

---

## 7. 檔案結構與建置

```
queue/queue.h            公開 API、結構、錯誤碼
queue/queue.c            排隊、Shared Memory 與 Lock 實作
tests/test_queue.c       多行程單元測試（不需要網路）
tools/queue_monitor.c    監看工具：attach 到共享記憶體，即時顯示排隊狀態與統計（截圖用）
queue/queue.mk           本模組的獨立建置規則
```

- 獨立建置會產生 `build/libqueue.a`。根目錄 Makefile 將 `queue/queue.c` 編譯後連結到 Server。Client 不需要連結此模組。
- 編譯使用 `-std=c11 -Wall -Wextra`，原始碼啟用 `_GNU_SOURCE`。連結使用 `-pthread -lrt`。
- `QUEUE_SHM_NAME`、`QUEUE_CAPACITY` 可用 `-D` 覆寫；測試程式使用 `/restaurant_queue_test` 與容量 131072，不會和執行中的 Server 衝突。
- `queue_debug_shm()` 僅供測試（T5 需要直接操作 mutex），正式程式不應使用。

常用指令（在專案根目錄）：

```bash
make -f queue/queue.mk                     # 編譯 libqueue.a、測試、監看工具
make -f queue/queue.mk queue-test          # 執行 T1、T3～T6
make -f queue/queue.mk queue-test-nolock   # 執行 T2 無鎖對照組
./build/queue_monitor                      # Server 執行時，每秒顯示排隊狀態（-1 只印一次）
make -f queue/queue.mk queue-clean
```

---

## 8. 測試計畫（提供報告截圖用）

| # | 測試 | 方法 | 預期結果 |
|---|------|------|----------|
| T1 | 號碼唯一性 | fork 8 個行程，每個取號 10,000 次，收集所有號碼 | 共 80,000 個號碼，恰好是 1..80000，**無重複、無遺漏** |
| T2 | 無鎖對照組 | 用 `-DQUEUE_NO_LOCK` 編譯後重跑 T1 | 出現重複號碼，**證明 Lock 的必要性**（PPT 對照用） |
| T3 | 取號與叫號並行 | 部分行程取號、部分行程叫號，同時進行 | 叫號嚴格依序遞增；最後 `take_count - call_count == waiting_count` |
| T4 | 佇列滿／空 | 連續取號超過容量；在空佇列上叫號 | 分別回傳 `QUEUE_ERR_FULL`、`QUEUE_ERR_EMPTY`，統計正確 |
| T5 | Robust 復原 | 子行程取得鎖後直接 `_exit()` | 父行程下一次加鎖成功，`lock_recoveries == 1`，後續操作正常 |
| T6 | 資源釋放 | create 後檢查 `/dev/shm`，destroy 後再檢查；另測 Worker 呼叫 destroy、獨立行程 attach | 物件先出現、後消失；Worker 無法刪除；attach 看到相同資料 |

### 8.1 實測結果（WSL Ubuntu，12 核心，gcc 15.2）

- T1, T3～T6：**34 項全部通過**。8 個行程取號 80,000 次，約 0.04 秒（約 220 萬次/秒），無重複、無遺漏。
- T2 無鎖對照組：同樣 80,000 次取號，最後號碼只到約 21,000，**出現約 6 萬個重複號碼**。
- T5：子行程持鎖時 `_exit`，下一次取號自動復原，拿到正確的 4 號，`lock_recoveries = 1`。


---

## 9. 已確認的決策

| 項目 | 決策 |
|------|------|
| 資料模型 | 環狀佇列（存號碼、取號時間） |
| Lock | pthread mutex（PROCESS_SHARED + ROBUST） |
| Shared Memory | POSIX `shm_open` + `mmap` |
| 額外功能 | 統計資料 |
| 不實作 | 取消號碼、重置佇列、可設定的客滿上限（只保留 ring buffer 本身的容量限制） |
