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

Run these commands from the repository root on Ubuntu or Ubuntu on WSL with GCC and Make. The Server and Queue are connected. Building the TCP executables with `make` requires the shared protocol sources in `common/`, which are still pending. The Queue tests can run independently.

### 1. Build and start the Server

Once the protocol sources are available, run this in Terminal 1.

```sh
make
./bin/server 9000
```

Keep this terminal open. The Server is ready when it prints `Listening on 127.0.0.1:9000`. Press `Ctrl+C` here to stop it and release the shared queue state.

### 2. Run the Client

Open Terminal 2 in the same Ubuntu or WSL environment and run this from the repository root.

```sh
./bin/client 127.0.0.1 9000
```

The menu accepts `1` to take a number, `2` to check the queue, `3` to call the next number, `4` to show request statistics, and `0` to exit. To try the full flow, enter `1`, `2`, `3`, `4`, then `0`, pressing Enter after each choice.

### 3. Run the stress test

Start a fresh Server in Terminal 1, then run this in Terminal 2 before sending any Client requests.

```sh
./bin/stress_test 127.0.0.1 9000 100
```

Expect `RESULT: PASS`, tickets `1..100`, `STATS total_req` of `101`, and `QUERY waiting` of `100`. Append `result.csv` to the command to save the per-request results.

### Queue tests and monitor

The first two commands build and run the Queue tests directly. To use the monitor, keep the Server running in another terminal. Omit `-1` to refresh once per second.

```sh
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
