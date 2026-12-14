# 餐廳排隊叫號系統｜共用開發規格 v1.0

日期：2026/12/08｜目標：12/13 完成測試，12/17 完成報告準備。

## 1. 系統範圍
使用 C11、GCC、Ubuntu/WSL、VS Code、Makefile、GitHub。TCP 預設 127.0.0.1:9000（可調整），禁止 HTTP/WebSocket。不做 GUI、資料庫、付款、取消排隊。每次啟動從 1 號重新發號。

Client 使用 pthread；正常模式可在操作選單之外，以背景 thread 定期查詢狀態（獨立 TCP socket）；壓測模式建立至少 100 條連線，同步發送取號請求。Server 採 master accept + fork，每個 child 處理一條連線上的一個請求後關閉；master 回收 child。Shared Memory（POSIX shm_open + mmap）在 fork 前建立，所有 child 共用排隊狀態與 process-shared mutex。

## 2. 統一封包（不可自行更改）
TCP binary protocol，所有整數 unsigned、big-endian；逐欄序列化，不直接傳 C struct。Header 固定 10 bytes：body_len (uint32, 4 bytes) + opcode (uint16, 2 bytes) + crc32 (uint32, 4 bytes)。CRC-32/ISO-HDLC（IEEE，測試字串 123456789 = 0xCBF43926），計算範圍為線上格式的前 6 bytes + Body，不含 CRC 欄位。CRC 僅偵測錯誤，非加密或防惡意竄改。

所有 request Body 為空（body_len=0）。所有 response Body 固定 20 bytes，依序為五個 uint32：status、ticket、current、waiting、total_requests。回應 opcode 與請求相同；無法辨識的 opcode 可原值回傳錯誤。未使用的 ticket 填 0；錯誤回應其餘欄位填 0。接收端必須完整讀取 Header/Body，處理 TCP partial read/write；長度超過 20 或截斷封包直接關閉連線，不配置任意大小記憶體。

| OpCode | 功能 | 成功結果 |
|---|---|---|
| 1 TAKE_NUMBER | 取號 | ticket 為新號碼 |
| 2 QUERY_STATUS | 查詢 | current、waiting |
| 3 CALL_NEXT | 叫下一號 | ticket 為叫到的號碼 |
| 4 GET_STATS | 統計 | total_requests |

status：0 OK、1 EMPTY（無人等待）、2 BAD_OPCODE、3 BAD_CRC、4 BAD_LENGTH、5 INTERNAL_ERROR。完整且長度安全的錯誤封包回傳錯誤後關閉；截斷或超長直接關閉。CRC 驗證失敗不得修改排隊狀態。CALL_NEXT 僅模擬店員操作，不實作身分驗證。

## 3. 四人分工與介面
- A（統籌）：common/protocol.h、protocol.c、crc32.c、crc32.h、socket_utils.c、socket_utils.h；規格、libcommon.a、README 與書面報告統整。
- B：server/server.c、worker.c、worker.h；TCP、fork、child 回收、SIGINT 安全關閉、5 秒 socket 收送逾時、Makefile、整合。
- C 負責 `queue/queue.h`、`queue/queue.c`，目前排隊邏輯與 Shared Memory／Lock 實作放在同一模組。另負責統整 PPT 與講稿。
- D 負責 `client/client.c`、`tests/test_stress.c`、`tests/test_server_faults.c`，以及多執行緒壓測、效能統計、集中測試及截圖。

共同介面（A/C 提供 header，B/D 引用）：
```c
// common/protocol.h
#include <stdint.h>
typedef struct { uint32_t status, ticket, current, waiting, total_requests; } QueueReply;
int send_request(int fd, uint16_t opcode);
int recv_request(int fd, uint16_t *opcode);
int send_reply(int fd, uint16_t opcode, const QueueReply *reply);
int recv_reply(int fd, uint16_t *opcode, QueueReply *reply);
// send/recv: 0 success, -1 I/O or truncated, -2 bad CRC,
// -3 invalid safe length, -4 oversized length (close immediately).
// queue/queue.h（不引用 protocol.h，完整說明見 docs/spec_c.md）
int queue_shm_create(void);   // master 在第一次 fork 前呼叫；QUEUE_OK 為成功
int queue_shm_destroy(void);  // master 在所有 child 結束後呼叫
typedef enum {
    QUEUE_REQUEST_UNKNOWN, QUEUE_REQUEST_TAKE, QUEUE_REQUEST_QUERY,
    QUEUE_REQUEST_CALL, QUEUE_REQUEST_STATS
} queue_request_kind_t;
typedef struct { uint32_t ticket, current, waiting, total_requests; } queue_request_result_t;
int queue_process_request(int worker_id, queue_request_kind_t kind,
                          queue_request_result_t *out);
```
Worker 將 opcode 轉為 queue_request_kind_t 後呼叫 queue_process_request，再把結果轉成 QueueReply：QUEUE_OK→OK、QUEUE_ERR_EMPTY→EMPTY、QUEUE_ERR_INVALID（未知指令）→BAD_OPCODE，其餘錯誤→INTERNAL_ERROR。worker_id 只用於分欄統計，由 Worker 以 getpid() % QUEUE_MAX_WORKERS 取得。初始 next_ticket=1、current=0、waiting=0、total_requests=0。每個通過封包驗證且進入 queue_process_request 的請求計數一次（含查詢、統計與業務錯誤）。同一把跨程序 mutex 保護計數、取號、叫號與回應快照；無人等待時 CALL_NEXT 不改 current。計數達 uint32 上限時回傳 QUEUE_ERR_LIMIT，拒絕會溢位的操作。master 使用 POSIX 共享記憶體（shm_open + ftruncate + mmap MAP_SHARED，物件為 /dev/shm/restaurant_queue），mutex 設為 PTHREAD_PROCESS_SHARED 與 PTHREAD_MUTEX_ROBUST；正常關閉先停止 accept、等待 child 全部結束，再呼叫 queue_shm_destroy（destroy mutex、munmap、shm_unlink）。避免 SIGPIPE 終止程序。

## 4. GitHub 與執行方式
`main` 保留可編譯版本。組員在各自分支開發，依團隊約定透過 Pull Request 合併。修改共用介面前先同步 header 並取得全組同意。根目錄執行 `make` 會建置 `bin/server`、`bin/client`、`bin/stress_test`、`bin/test_server_faults` 和 `lib/libcommon.a`。編譯選項包含 `-std=c11 -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -Wall -Wextra -pthread`。操作方式見 [中文 README](../README_zh.md)。帳密、Token 和編譯產物應留在本機。

## 5. 驗收與時程
12/8：共用規格與 header 骨架；12/9–10：各自實作；12/11：首次整合；12/12–13：集中測試、除錯、截圖；12/14–16：報告/PPT/講稿；12/17：演練。

驗收：make 成功；正常取號、查詢、叫號、空隊列；全新 server 上 100 條 TCP 連線先建立再同步送出請求（記錄實際成功連線數），預期 100 個唯一號碼、waiting=100；GET_STATS 應為 101（僅上述請求時）。測試 CRC 錯誤、截斷、逾時、斷線後仍可服務；SIGINT 後 child 全數退出且共享資源釋放。加分：成功/失敗數、平均及 P95 latency、每秒完成請求數（標明計時範圍）。每位組員提供自己的測試截圖與技術說明；D 集中壓測，C 統整 PPT/講稿，A 統整書面報告。README 記載真實分工、建置及操作方式。

2026/12/14 在 Ubuntu 驗證 `main`（`17dd975`）。完整建置可在 `-Werror` 下通過。協定與 Queue 單元測試、顧客取號與店員叫號、背景通知、100 條同步連線壓測、異常測試及 `SIGINT` 後共享記憶體釋放均已通過。全新 Server 的壓測取得 1–100 號，沒有重複，`GET_STATS` 為 101，等待人數為 100。
