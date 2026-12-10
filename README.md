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

Use Ubuntu or Ubuntu on WSL with GCC and Make. Run commands from the repository root. The full build is pending the shared protocol module and Server–Queue API integration. The queue tests can run independently.

```sh
make -f queue/queue.mk queue-test
```

Once integration is complete, build with `make` and start the server with `./bin/server 9000`. In another terminal, run `./bin/client 127.0.0.1 9000` for interactive use or `./bin/stress_test 127.0.0.1 9000 100` against a freshly started server to test 100 concurrent connections.

## Team and responsibilities

| Role | GitHub | Responsibilities |
| --- | --- | --- |
| A | [TsaiYunFang](https://github.com/TsaiYunFang) | Shared protocol, CRC32, socket utilities and project coordination |
| B | [Ynn622](https://github.com/Ynn622) | TCP server, worker processes, graceful shutdown and build integration |
| C | [xxuaan115ab8012](https://github.com/xxuaan115ab8012) | Queue logic, shared memory and locking |
| D | [yhcsy](https://github.com/yhcsy) | Interactive client, concurrent stress testing and performance metrics |
