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

請在 Ubuntu 或 WSL 上的 Ubuntu 使用 GCC 和 Make，並從專案根目錄執行指令。完整建置仍待共用協定模組合入，以及 Server 與 Queue 的 API 整合。目前可以單獨執行排隊模組測試。

```sh
make -f queue/queue.mk queue-test
```

整合完成後，執行 `make` 建置，再用 `./bin/server 9000` 啟動 Server。另開終端機執行 `./bin/client 127.0.0.1 9000`，或對剛啟動的 Server 執行 `./bin/stress_test 127.0.0.1 9000 100`，測試 100 條同時連線。

## 組員與分工

| 組員 | GitHub | 分工 |
| --- | --- | --- |
| A | [TsaiYunFang](https://github.com/TsaiYunFang) | 共用協定、CRC32、socket 共用函式與專案統籌 |
| B | [Ynn622](https://github.com/Ynn622) | TCP Server、Worker 行程、安全關閉與建置整合 |
| C | [xxuaan115ab8012](https://github.com/xxuaan115ab8012) | 排隊邏輯、共享記憶體與鎖 |
| D | [yhcsy](https://github.com/yhcsy) | 互動式 Client、併發壓力測試與效能統計 |
