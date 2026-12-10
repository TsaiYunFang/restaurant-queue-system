# Server 核心與整合規格書（B）

> 專題：高併發主從式網路服務系統｜餐廳排隊叫號系統  
> 負責人：B｜TCP Server、Worker 管理、安全關閉、Makefile、整合測試  
> 分支：`feature/server`｜驗收環境：Ubuntu／WSL、GCC、C11

共用封包、公開介面與驗收條件依 [SPEC.md](SPEC.md)。C 的資料結構、鎖與內部操作見 [spec_c.md](spec_c.md)。下列介面差異在整合前以團隊確認的版本為準。

## 1. 模組範圍與檔案

| 檔案 | 職責 |
| --- | --- |
| `server/server.c` | 驗證 port、開啟 TCP 監聽、`accept`／`fork`、設定收送逾時、回收子行程、安全關閉 |
| `server/worker.c`、`server/worker.h` | 處理單條連線上的一個請求，呼叫 A 的協定函式及 C 的排隊介面 |
| `Makefile` | 建置 `bin/server`、`bin/client`、`bin/stress_test`、`lib/libcommon.a` |

## 2. Master 與 Worker 生命週期

1. Master 預設監聽 IPv4 loopback `127.0.0.1:9000`。`./bin/server [port]` 可指定 `1` 到 `65535` 的十進位 port。
2. Master 在第一次 `fork` 前呼叫 `queue_init()`。初始化失敗即關閉監聽 socket 並結束。
3. Master 用 `pselect()` 等待連線或訊號。每次 `accept()` 成功後 `fork` 一個 Worker。Master 關閉自己的連線 socket 副本，Worker 關閉自己的監聽 socket 副本。
4. Worker 將連線設為阻塞模式，設定 `SO_RCVTIMEO` 和 `SO_SNDTIMEO` 各 5 秒。這是 socket 收送呼叫的逾時。Worker 處理完一個請求後關閉連線並退出。Server 忽略 `SIGPIPE`，讓寫入失敗由 I/O 回傳值處理。
5. `SIGCHLD` 喚醒 Master，由主迴圈用 `waitpid(..., WNOHANG)` 回收已退出的子行程。收到 `SIGINT` 時，handler 設定旗標，Master 關閉監聽 socket，讓已接線的 Worker 處理完畢或逾時，再等所有子行程退出，最後呼叫 `queue_destroy()`。C 若採具名共享記憶體，`shm_unlink` 由 C 的銷毀流程處理。

## 3. Worker 的協定介面

`worker_handle_request(int client_fd, QueueState *state)` 接收已連線的 socket 和 Master 建立的共用狀態。呼叫端負責關閉 socket。回傳 `0` 表示已送出回應或按規格直接關線，`-1` 表示送出回應失敗。

| `recv_request()` 或排隊操作結果 | Worker 行為 |
| --- | --- |
| `recv_request()` 回傳 `0` | 呼叫一次 `queue_execute()`。若回傳 `0`，送出 C 填好的 `QueueReply`，包含 `EMPTY` 和 `BAD_OPCODE` |
| `queue_execute()` 回傳 `-1` | 回覆 `INTERNAL_ERROR`（5），其餘欄位填 0 |
| `recv_request()` 回傳 `-2` 或 `-3` | 分別回覆 `BAD_CRC`（3）或 `BAD_LENGTH`（4），其餘欄位填 0，跳過排隊操作 |
| `recv_request()` 回傳 `-1` 或 `-4` | I/O 失敗（含逾時）、截斷或超長，直接關線 |

回應沿用請求的 `opcode`。A 的 `recv_request()` 在可回覆的 `-2`、`-3` 路徑仍需提供原 `opcode`，這項行為待正式模組驗證。Partial read/write、序列化及 CRC 由 A 的函式處理。

## 4. 與 C 的整合項目

B 目前呼叫 `queue_init()`、`queue_execute()`、`queue_destroy()`，並透過 `QueueState *` 傳遞共用狀態。C 的規格使用 `queue_shm_create()`／`queue_shm_destroy()` 和個別業務函式，目前兩套 API 無法直接連結。建議在 C 模組提供符合共用規格的介面，由同一個臨界區完成請求計數、排隊操作與回應快照。

| 比對項目 | 整合前需處理的差異 |
| --- | --- |
| 統計 | 共用規格要求每個進入 `queue_execute()` 的請求計一次，包含 `GET_STATS`、`EMPTY`、`BAD_OPCODE`。C 的 `queue_get_stats()` 可保留為監看用快照。協定上的 `GET_STATS` 需在同一次持鎖期間完成計數並取得回應快照。先取 100 次號、再查一次統計，應回傳 101。 |
| Worker ID | C 用 `0–63` 的 `worker_id` 做統計。B 採每條連線一個新 Worker。若保留這 64 個統計欄位，需確認其分組方式，避免把欄位數當成 Worker 或連線上限。 |
| 回應欄位與上限 | 查詢 request body 為空，走整體狀態查詢。等待時間、個別票號查詢及每 Worker 統計可留在 C 內部。C 的 `QUEUE_ERR_FULL` 與 `uint64_t` 統計需依共用狀態碼、`uint32_t` 上限處理。 |
| Shared Memory | 共用規格採匿名 `MAP_SHARED`，C 採具名 POSIX Shared Memory。兩者都可在 fork 前建立並由 Worker 繼承。若團隊採用具名方式，需確認同名物件的所有權，避免第二個 Server 啟動時清掉仍在使用的名稱。 |
| 目錄與建置 | 目前 Makefile 使用 `queue/queue.c`、`queue/ipc.c` 和 `-Iqueue`。C 文件採 `include/queue.h`、`src/queue/queue.c` 及 `queue.mk`。拿到 C 分支原始碼後，依團隊採用的目錄與連結方式調整 Makefile。 |

## 5. 建置與驗收

正式 A、C 模組合入後可用 `make bin/server` 單獨建置 Server。A、C、D 到齊後執行完整 `make`。以 `./bin/server 9000` 啟動，Server 與 Client 在同一 Ubuntu／WSL 環境執行。

| 測試 | 驗收條件 |
| --- | --- |
| 正常操作 | 取號從 1 開始，查詢等待人數正確，依序叫號，空隊列回覆 `EMPTY` |
| 100 條同時連線 | 全新 Server 上先建立 100 條連線再送取號，取得連續且唯一的 `1–100`。接著送 `GET_STATS` 應得到 `total_requests=101`，再送 `QUERY_STATUS` 確認 `waiting=100` |
| 封包與斷線 | 分段送入有效封包時能正常處理。CRC 或安全長度錯誤時回錯誤碼。截斷、超長或接收逾時後關線，後續仍可服務 |
| 回收與關閉 | 連線結束後沒有殭屍行程。`Ctrl-C` 後停止接線，所有 Worker 結束再釋放共享資源。若採具名方式，在 Ubuntu／WSL 檢查對應的 `/dev/shm` 項目消失 |

### 目前驗證狀態

- 已以 macOS 和暫存 A／C 替身驗證 100 條連線、唯一號碼、`GET_STATS=101`、分段與錯誤封包、5 秒接收逾時、子行程回收及 `SIGINT` 關閉順序。
- 正式 A／C／D 模組尚未出現在目前的工作目錄。Ubuntu／WSL 整合時，優先驗證 C 的統計與共享記憶體生命週期，其次是 A 的錯誤回應 `opcode`、D 的操作與壓測程式。
