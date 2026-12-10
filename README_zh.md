# 餐廳排隊叫號系統

[英文版 README](README.md)

<p align="center">
  <img src="https://img.shields.io/badge/C-C11-00599C?logo=c&amp;logoColor=white" alt="C11">
  <img src="https://img.shields.io/badge/Compiler-GCC-A42E2B?logo=gnu&amp;logoColor=white" alt="GCC">
  <img src="https://img.shields.io/badge/Build-GNU%20Make-555555?logo=gnu&amp;logoColor=white" alt="GNU Make">
  <img src="https://img.shields.io/badge/Platform-Ubuntu%20%2F%20WSL-E95420?logo=ubuntu&amp;logoColor=white" alt="Ubuntu / WSL">
  <img src="https://img.shields.io/badge/Protocol-TCP-2563EB" alt="TCP">
</p>

---

這是以 C11 撰寫的網路系統課程專案。顧客可以取號並查詢排隊狀態，店員可以叫下一號。TCP Server 每接到一條連線就用 `fork()` 建立一個 Worker，所有 Worker 透過共享記憶體共用排隊狀態。

## 建置與執行

請在 Ubuntu 或 WSL 上的 Ubuntu 使用 GCC 和 Make，並從專案根目錄執行指令。Server 已接上 Queue。完整 `make` 仍需等 `common/` 的共用協定程式合入，目前可以單獨執行 Queue 測試。

### 1. 建置並啟動 Server

共用協定合入後，在第一個終端機執行以下指令。

```sh
make
./bin/server 9000
```

看到 `Listening on 127.0.0.1:9000` 就表示 Server 已開始監聽。保持這個終端機開啟，結束時按 `Ctrl+C`，Server 會停止接線並釋放共享排隊狀態。

### 2. 啟動 Client

在同一個 Ubuntu／WSL 環境另開終端機，從專案根目錄執行。

```sh
./bin/client 127.0.0.1 9000
```

選單的 `1` 是取號、`2` 是查詢、`3` 是叫下一號、`4` 是查看統計、`0` 是離開。可依序輸入 `1`、`2`、`3`、`4`、`0`，每次按 Enter，試跑一遍基本流程。

### 3. 執行壓測

在第一個終端機重新啟動 Server。讓壓測成為這次啟動後的第一批請求，再到第二個終端機執行。

```sh
./bin/stress_test 127.0.0.1 9000 100
```

預期顯示 `RESULT: PASS`、號碼 `1..100`、`STATS total_req` 為 `101`，以及 `QUERY waiting` 為 `100`。在指令最後加上 `result.csv`，可把逐筆結果存成 CSV。

### Queue 測試與監看工具

前兩條指令會各自建置並執行 Queue 測試。執行監看工具時，請讓 Server 在另一個終端機保持運作。`-1` 只顯示一次，省略則每秒更新。

```sh
make -f queue/queue.mk queue-test
make -f queue/queue.mk queue-test-nolock
make -f queue/queue.mk build/queue_monitor
./build/queue_monitor -1
```

## 組員與分工

| 組員 | GitHub | 分工 |
| --- | --- | --- |
| A | [TsaiYunFang](https://github.com/TsaiYunFang) | 共用協定、CRC32、socket 共用函式與專案統籌 |
| B | [Ynn622](https://github.com/Ynn622) | TCP Server、Worker 行程、安全關閉與建置整合 |
| C | [xxuaan115ab8012](https://github.com/xxuaan115ab8012) | 排隊邏輯、共享記憶體與鎖 |
| D | [yhcsy](https://github.com/yhcsy) | 互動式 Client、併發壓力測試與效能統計 |
