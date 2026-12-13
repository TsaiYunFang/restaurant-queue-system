# Server 核心與整合規格書（B）

> 專題：高併發主從式網路服務系統｜餐廳排隊叫號系統  
> 負責人：B｜TCP Server、Worker 管理、安全關閉、Makefile、整合測試  
> 分支：`feature/server`｜驗收環境：Ubuntu／WSL、GCC、C11

共用封包、公開介面與驗收條件依 [spec.md](spec.md)。

## 1. 模組範圍與檔案

| 檔案 | 職責 |
| --- | --- |
| `server/server.c` | 驗證 port、開啟 TCP 監聽、`accept`／`fork`、設定收送逾時、回收子行程、安全關閉 |
| `server/worker.c`、`server/worker.h` | 處理單條連線上的一個請求，呼叫 A 的協定函式及 C 的排隊介面 |
| `Makefile` | 建置 `bin/server`、`bin/client`、`bin/stress_test`、`lib/libcommon.a` |

## 2. Master 與 Worker 生命週期

1. Master 預設監聽 IPv4 loopback `127.0.0.1:9000`。`./bin/server [port]` 可指定 `1` 到 `65535` 的十進位 port。
2. Master 在第一次 `fork` 前呼叫 C 的 `queue_shm_create()`。初始化失敗即關閉監聽 socket 並結束。
3. Master 用 `pselect()` 等待連線或訊號。每次 `accept()` 成功後 `fork` 一個 Worker。Master 關閉自己的連線 socket 副本，Worker 關閉自己的監聽 socket 副本。
4. Worker 將連線設為阻塞模式，設定 `SO_RCVTIMEO` 和 `SO_SNDTIMEO` 各 5 秒。這是 socket 收送呼叫的逾時。Worker 處理完一個請求後關閉連線並退出。Server 忽略 `SIGPIPE`，讓寫入失敗由 I/O 回傳值處理。
5. `SIGCHLD` 喚醒 Master，由主迴圈用 `waitpid(..., WNOHANG)` 回收已退出的子行程。收到 `SIGINT` 時，handler 設定旗標，Master 關閉監聽 socket，讓已接線的 Worker 處理完畢或逾時，再等所有子行程退出，最後呼叫 `queue_shm_destroy()` 釋放具名共享記憶體。

## 3. Worker 的協定介面

`worker_handle_request(int client_fd)` 接收已連線的 socket，透過 `fork` 繼承 Master 建立的共用狀態。呼叫端負責關閉 socket。回傳 `0` 表示已送出回應或按規格直接關線，`-1` 表示送出回應失敗。

| `recv_request()` 或排隊操作結果 | Worker 行為 |
| --- | --- |
| `recv_request()` 回傳 `0` | 將指令轉成排隊操作，呼叫一次 `queue_process_request()`，再將結果組成 `QueueReply` |
| 排隊操作失敗 | 無人等待回覆 `EMPTY`，未知指令回覆 `BAD_OPCODE`，佇列已滿或計數達上限等錯誤回覆 `INTERNAL_ERROR`。其餘欄位填 0 |
| `recv_request()` 回傳 `-2` 或 `-3` | 分別回覆 `BAD_CRC`（3）或 `BAD_LENGTH`（4），其餘欄位填 0，跳過排隊操作 |
| `recv_request()` 回傳 `-1` 或 `-4` | I/O 失敗（含逾時）、截斷或超長，直接關線 |

回應沿用請求的 `opcode`。A 的 `recv_request()` 在可回覆的 `-2`、`-3` 路徑會提供原 `opcode`，已用正式模組驗證。Partial read/write、序列化及 CRC 由 A 的函式處理。

## 4. 與 C 的整合項目

本分支從 B 直接使用 C 既有的 `queue_shm_create()` 和 `queue_shm_destroy()`，並新增 `queue_process_request()` 接收已驗證的網路操作。在同一個臨界區完成請求計數、排隊操作及回應快照，保留共用規格的封包和狀態碼。此介面已取代共用規格初稿的 `queue_init`／`queue_execute`，[spec.md](spec.md) 與 [spec_c.md](spec_c.md) 均已更新。

| 項目 | 本分支的整合方式 |
| --- | --- |
| 統計 | 網路請求包含 `GET_STATS`、`EMPTY` 和 `BAD_OPCODE`，每次都在鎖內計次。`queue_get_stats()` 仍供監看工具讀取快照。先取 100 次號，再查一次網路統計應回傳 101。 |
| Worker ID | Worker 的 PID 對 64 取餘數，作為 C 的統計索引。多個 Worker 可以共用一個統計欄位，連線數由 Server 和系統資源決定。 |
| 回應欄位與上限 | 空的查詢 request body 取得整體狀態。回應使用 `uint32_t`，超出請求計數或發號範圍時回覆 `INTERNAL_ERROR`，避免溢位。 |
| Shared Memory | 全組採用 C 的具名 POSIX Shared Memory（`shm_open` + `mmap`，物件為 `/dev/shm/restaurant_queue`）。Master 在 fork 前建立，Worker 繼承映射。`queue_shm_create()` 會先清除同名舊物件，所以同一台機器只能執行一個 Server：同 port 的第二個 Server 會在 `bind` 失敗而結束，不會動到共享記憶體；改用其他 port 啟動則會清掉仍在使用的名稱，應避免。 |
| 目錄與建置 | 根目錄 Makefile 使用 `queue/queue.c` 和 `-Iqueue`。C 的模組測試可從根目錄執行 `make -f queue/queue.mk queue-test`。 |

## 5. 建置與驗收

A、C、D 的模組均已合入，執行完整 `make` 即可建置全部程式，也可用 `make bin/server` 單獨建置 Server。以 `./bin/server 9000` 啟動，Server 與 Client 在同一 Ubuntu／WSL 環境執行。

| 測試 | 驗收條件 |
| --- | --- |
| 正常操作 | 取號從 1 開始，查詢等待人數正確，依序叫號，空隊列回覆 `EMPTY` |
| 100 條同時連線 | 全新 Server 上先建立 100 條連線再送取號，取得連續且唯一的 `1–100`。接著送 `GET_STATS` 應得到 `total_requests=101`，再送 `QUERY_STATUS` 確認 `waiting=100` |
| 封包與斷線 | 分段送入有效封包時能正常處理。CRC 或安全長度錯誤時回錯誤碼。截斷、超長或接收逾時後關線，後續仍可服務 |
| 回收與關閉 | 連線結束後沒有殭屍行程。`Ctrl-C` 後停止接線，所有 Worker 結束再釋放共享資源。在 Ubuntu／WSL 檢查 `/dev/shm/restaurant_queue` 已消失 |

### 目前驗證狀態

- 已以 macOS 和暫存 A／C 替身驗證 100 條連線、唯一號碼、`GET_STATS=101`、分段與錯誤封包、5 秒接收逾時、子行程回收及 `SIGINT` 關閉順序。
- 在 Ubuntu 使用暫存的 A 協定實作，已驗證 B 的 Server、C 的 Queue 與 D 的 Client。互動操作通過，100 條同步連線取得 1–100 號，`GET_STATS` 回傳 101，`QUERY_STATUS` 回傳等待人數 100。`SIGINT` 後確認共享記憶體已釋放。
- 2026/12/13 合入 A 的正式共用協定後，在 WSL Ubuntu 重跑：`make` 建置成功且無警告；100 條同步連線 `RESULT: PASS`（1–100 號、`GET_STATS=101`、`waiting=100`）；CRC 錯誤、未知指令、長度錯誤分別回覆 `BAD_CRC`、`BAD_OPCODE`、`BAD_LENGTH` 且回應沿用原 `opcode`；超長、截斷封包直接關線，只送一半的封包在 5 秒後逾時關線，之後仍可服務；`SIGINT` 後 Server 結束且 `/dev/shm/restaurant_queue` 已釋放。
