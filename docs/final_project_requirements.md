# Final Project Requirements

**High-Concurrency Client–Server Network Service System**

[Original course assignment](https://sites.google.com/mail.ntut.edu.tw/sysprogram/exam?authuser=0#h.1ffww6j3a3i1)

## 1. Project Goal

Develop a client–server network system with high concurrency, a custom protocol, and fault tolerance. The project should demonstrate mastery of operating system mechanisms (processes, threads, and IPC) and software architecture design.

## 2. Technical Requirements

### Client and Stress Testing

- Use a **multithreaded architecture**.
- Simulate **at least 100 concurrent connections** sending requests to the server simultaneously to verify its load capacity.
- **Bonus** — Report latency and throughput statistics.

### Server and IPC

- Use a **multiprocess architecture** to handle connections, such as a prefork or master–worker design.
- Use **inter-process communication (IPC)** for data exchange or state synchronization between processes. Examples include shared memory, message queues, pipes, and Unix domain sockets. The shared state could track total requests or contain cached data.

### Communication Protocol

- Define a **custom application-layer protocol** with an explicit header and body structure.
- **HTTP and WebSocket are prohibited**, along with other existing application-layer protocols.

Example packet layout:

```text
[Packet Length (4 bytes)] + [OpCode (2 bytes)] + [Checksum] + [Data Content]
```

### Software Architecture

- Package shared functionality, such as socket wrappers, protocol parsing, or logging, in a **static library (`.a`) or dynamic library (`.so`)** that both the client and server use.

## 3. Service Scenarios

The server must implement actual business logic. Choose one of the examples below or define your own scenario.

| Scenario | Example behavior |
| --- | --- |
| Image processing | The client sends a binary image. The server passes it to worker processes through IPC for filtering or recognition and returns the result. |
| Real-time trading | Simulate bank deposits and withdrawals. Use IPC and locking to preserve data consistency (ACID) when multiple processes access account balances. |
| IoT or map state synchronization | Multiple clients upload location coordinates. The server aggregates them and broadcasts updates to other clients. |

## 4. Security and Reliability

Implement **at least one security measure** and **at least one reliability measure**. Explain the design rationale in the documentation and provide runtime screenshots as evidence.

### Security Options

- **Integrity check** — Use a checksum or CRC to detect transmission errors.
- **Encryption** — Encrypt the payload, for example with XOR or AES, to avoid sending plaintext.
- **Authentication** — Implement a simple login handshake.

### Reliability Options

- **Keep-alive or heartbeat** — Detect disconnections and support automatic reconnection.
- **Graceful shutdown** — Safely shut down server processes and release IPC resources when the server receives a signal such as `SIGINT`.
- **Timeout handling** — Handle request timeouts caused by network congestion or a busy server.

## 5. Team Collaboration and Submission

- Each team member must develop **at least one functional module**. List each person's role in the README.
- Host the source code on **GitHub**.
- Include a **`Makefile` or `CMakeLists.txt`** so the instructor or TA can build and test the project.
