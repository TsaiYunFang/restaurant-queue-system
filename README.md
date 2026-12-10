# restaurant-queue-system
High-Concurrency Restaurant Queuing and Calling System - Network Systems Final Project

## 專案目錄

| 位置 | 內容 |
| --- | --- |
| `server/` | TCP Server 與 Worker |
| `client/` | 互動式 Client |
| `queue/` | 排隊邏輯、共享記憶體與 C 模組建置規則 |
| `common/` | 共用協定、CRC32 與 socket 函式，隨 A 模組合入 |
| `tests/` | 模組測試與 TCP 壓測程式 |
| `tools/` | 排隊狀態監看工具 |
| `docs/` | [共用規格](docs/spec.md)、[B 的 Server 規格](docs/spec_b.md)、[C 的排隊與 IPC 規格](docs/spec_c.md) |

在 Ubuntu／WSL 的專案根目錄執行 `make -f queue/queue.mk queue-test` 可單獨驗證排隊模組。共用協定與跨模組介面整合完成後，從根目錄執行 `make` 建置整套程式。
