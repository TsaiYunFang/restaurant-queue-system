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

請在 Ubuntu 或 WSL 上的 Ubuntu 使用 GCC 和 Make，並從專案根目錄執行指令。`make` 會建置 Server、Client、壓測程式和異常測試工具。

### 1. 建置並啟動 Server

在第一個終端機執行以下指令。

```sh
make
./bin/server 9000
```

看到 `Listening on 127.0.0.1:9000` 就表示 Server 已開始監聽。共享記憶體使用固定名稱，同一台機器一次請只啟動一個 Server。結束時按 `Ctrl+C` 關閉並釋放共享記憶體。

### 2. 啟動 Client

在同一個 Ubuntu／WSL 環境另開終端機。要同時試顧客和店員，在兩個終端機分開執行。

```sh
./bin/client 127.0.0.1 9000 customer
./bin/client 127.0.0.1 9000 staff
```

省略 `customer` 或 `staff` 時，先按 `C` 選擇顧客，或按 `S` 選擇店員。每次輸入後按 Enter 確認。

| 按鍵 | 顧客 | 店員 |
| --- | --- | --- |
| `E` | 取號 | 叫下一號 |
| `R` | 查詢排隊狀態 | 查詢排隊狀態 |
| `S` | — | 查看統計 |
| `Q` | 離開 | 離開 |

顧客取號後，Client 會自動查詢排隊進度。

### 3. 執行壓測

在第一個終端機重新啟動 Server。讓壓測成為這次啟動後的第一批請求，再到第二個終端機執行。

```sh
./bin/stress_test 127.0.0.1 9000 100
```

預期顯示 `RESULT: PASS`、號碼 `1..100`、`STATS total_req` 為 `101`，以及 `QUERY waiting` 為 `100`。在指令最後加上 `result.csv`，可把逐筆結果存成 CSV。

### 協定、Queue 測試與監看工具

協定和 Queue 單元測試可單獨執行。`test_server_faults` 需要先啟動 Server，測試會送出請求並取一張票，跑完請重啟 Server 再做壓測。監看工具也需要 Server 保持運作。`-1` 只顯示一次，省略則每秒更新。

```sh
make common-test
./bin/test_server_faults 127.0.0.1 9000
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
