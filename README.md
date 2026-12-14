# Restaurant Queue System

[中文版 README](README_zh.md)


<p align="center">
  <img src="https://img.shields.io/badge/C-C11-00599C?logo=c&amp;logoColor=white" alt="C11">
  <img src="https://img.shields.io/badge/Compiler-GCC-A42E2B?logo=gnu&amp;logoColor=white" alt="GCC">
  <img src="https://img.shields.io/badge/Build-GNU%20Make-555555?logo=gnu&amp;logoColor=white" alt="GNU Make">
  <img src="https://img.shields.io/badge/Platform-Ubuntu%20%2F%20WSL-E95420?logo=ubuntu&amp;logoColor=white" alt="Ubuntu / WSL">
  <img src="https://img.shields.io/badge/Protocol-TCP-2563EB" alt="TCP">
</p>


---

A network systems course project written in C11. The system lets customers take a number and check the queue, and lets staff call the next number. A TCP server forks one worker per connection. Workers share queue state in shared memory.

## Build and run

Run these commands from the repository root on Ubuntu or Ubuntu on WSL with GCC and Make. `make` builds the server, client, stress test, and fault test.

### 1. Build and start the Server

Run this in Terminal 1.

```sh
make
./bin/server 9000
```

The Server is ready when it prints `Listening on 127.0.0.1:9000`. Run one Server at a time on the same machine because it uses a fixed shared memory name. Press `Ctrl+C` to stop it and release that memory.

### 2. Run the Client

Open Terminal 2 in the same Ubuntu or WSL environment. To try both roles at once, open a separate terminal for each.

```sh
./bin/client 127.0.0.1 9000 customer
./bin/client 127.0.0.1 9000 staff
```

Omit `customer` or `staff` to choose a role with `C` or `S`. In either role, `E` takes a number or calls the next guest, `R` refreshes the queue, and `Q` quits. Staff can press `S` to view statistics. Press Enter after each choice. After getting a ticket, the customer receives automatic queue updates.

### 3. Run the stress test

Start a fresh Server in Terminal 1, then run this in Terminal 2 before sending any Client requests.

```sh
./bin/stress_test 127.0.0.1 9000 100
```

Expect `RESULT: PASS`, tickets `1..100`, `STATS total_req` of `101`, and `QUERY waiting` of `100`. Append `result.csv` to the command to save the per-request results.

### Protocol tests, Queue tests, and monitor

The protocol and Queue tests run independently. Run `test_server_faults` against a running Server. It sends test requests and takes a ticket, so restart the Server before running the stress test. The monitor also needs a running Server. Omit `-1` to refresh once per second.

```sh
make common-test
./bin/test_server_faults 127.0.0.1 9000
make -f queue/queue.mk queue-test
make -f queue/queue.mk queue-test-nolock
make -f queue/queue.mk build/queue_monitor
./build/queue_monitor -1
```

## Team and responsibilities

| Role | GitHub | Responsibilities |
| --- | --- | --- |
| A | [TsaiYunFang](https://github.com/TsaiYunFang) | Shared protocol, CRC32, socket utilities and project coordination |
| B | [Ynn622](https://github.com/Ynn622) | TCP server, worker processes, graceful shutdown and build integration |
| C | [xxuaan115ab8012](https://github.com/xxuaan115ab8012) | Queue logic, shared memory and locking |
| D | [yhcsy](https://github.com/yhcsy) | Interactive client, concurrent stress testing and performance metrics |
