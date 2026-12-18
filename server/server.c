#include "worker.h"
#include "queue.h"
#include "server_log.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { DEFAULT_PORT = 9000, SOCKET_TIMEOUT_SECONDS = 5, STATUS_INTERVAL_SECONDS = 2 };

static const char listen_address[] = "127.0.0.1";
static volatile sig_atomic_t shutdown_requested;

/*
 * 用途：記錄關閉要求，或以 SIGCHLD 喚醒等待中的 master。
 * signal_number：收到的訊號編號。
 * 回傳值：無。
 */
static void handle_signal(int signal_number)
{
    if (signal_number == SIGINT) {
        shutdown_requested = 1;
    }
}

/*
 * 用途：註冊訊號處理，並產生 pselect 等待期間使用的訊號遮罩。
 * wait_mask：輸出參數，成功時可用來解除 SIGINT 和 SIGCHLD 的阻擋。
 * 回傳值：0 成功，-1 失敗並設定 errno。
 */
static int setup_signals(sigset_t *wait_mask)
{
    /* 平時阻擋這兩個訊號，由 pselect 切換遮罩時一併進入等待。 */
    sigset_t blocked_signals;
    sigemptyset(&blocked_signals);
    sigaddset(&blocked_signals, SIGINT);
    sigaddset(&blocked_signals, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &blocked_signals, wait_mask) == -1) {
        return -1;
    }
    sigdelset(wait_mask, SIGINT);
    sigdelset(wait_mask, SIGCHLD);

    struct sigaction action = {.sa_handler = handle_signal};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) == -1) {
        return -1;
    }
    action.sa_flags = SA_NOCLDSTOP;
    if (sigaction(SIGCHLD, &action, NULL) == -1) {
        return -1;
    }
    /* 讓已斷線的 Client 造成的寫入錯誤走一般 I/O 錯誤處理。 */
    action.sa_handler = SIG_IGN;
    action.sa_flags = 0;
    return sigaction(SIGPIPE, &action, NULL);
}

/*
 * 用途：在 IPv4 loopback 建立非阻塞的 TCP 監聽 socket。
 * port：以主機位元組順序表示的 TCP port。
 * 回傳值：成功時為監聽 socket 的 fd，失敗時為 -1 並設定 errno。
 */
static int open_listener(uint16_t port)
{
    int listener = socket(AF_INET, SOCK_STREAM, 0);     // 建立 Socket 並回傳 FD
    if (listener == -1) {
        return -1;
    }

    const int reuse_address = 1;
    const struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr = {.s_addr = inet_addr(listen_address)}
    };
    /* fd_set 只能容納小於 FD_SETSIZE 的 fd。 */
    if (listener >= FD_SETSIZE) {
        close(listener);
        errno = EMFILE;
        return -1;
    }
    if (fcntl(listener, F_SETFL, O_NONBLOCK) == -1 ||
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse_address, sizeof(reuse_address)) == -1 ||
        bind(listener, (const struct sockaddr *)&address, sizeof(address)) == -1 ||
        listen(listener, SOMAXCONN) == -1) {
        int saved_errno = errno;
        close(listener);
        errno = saved_errno;
        return -1;
    }

    return listener;
}

/*
 * 用途：回收 child。關閉期間可等待到所有 child 都結束。
 * options：平時傳入 WNOHANG（立刻回傳狀態），關閉時傳入 0（Blocked）。
 * 回傳值：0 表示目前沒有可回收的 child 或所有 child 均已結束，-1 表示 waitpid 失敗。
 */
static int reap_children(int options)
{
    /* 一次 SIGCHLD 可能代表多個 child 已退出，持續回收到 waitpid 回報沒有可回收的 child。 */
    for (;;) {
        pid_t child = waitpid(-1, NULL, options);
        if (child > 0 || (child == -1 && errno == EINTR)) {
            continue;
        }
        if (child == 0 || errno == ECHILD) {
            return 0;
        }
        return -1;
    }
}

/*
 * 用途：在 child 處理一條 TCP 連線並結束程序。
 * client_fd：由 accept 取得的連線 socket。
 * listener：由 master 繼承的監聽 socket，child 會關閉其副本。
 * wait_mask：child 恢復執行時使用的訊號遮罩。
 * 回傳值：無。此函式會以 _exit() 結束 child。
 */
static void serve_client(int client_fd, int listener, const sigset_t *wait_mask)
{
    close(listener);

    /* Ctrl+C 會送給前景程序群組。Child 先設定忽略 SIGINT，再解除阻擋，讓 master 統一收尾。 */
    struct sigaction ignore_interrupt = {.sa_handler = SIG_IGN};
    sigemptyset(&ignore_interrupt.sa_mask);
    /* 連線轉為阻塞模式，並限制個別 socket 收送呼叫的等待時間。 */
    const struct timeval timeout = {.tv_sec = SOCKET_TIMEOUT_SECONDS};
    int flags = fcntl(client_fd, F_GETFL);

    // Worker 開始處理 Client 前的設定與錯誤檢查
    if (flags == -1 || sigaction(SIGINT, &ignore_interrupt, NULL) == -1 ||
        sigprocmask(SIG_SETMASK, wait_mask, NULL) == -1 ||
        fcntl(client_fd, F_SETFL, flags & ~O_NONBLOCK) == -1 ||
        setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == -1 ||
        setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == -1) {
        perror("configure client socket");
        close(client_fd);
        _exit(EXIT_FAILURE);
    }

    int result = worker_handle_request(client_fd);
    close(client_fd);
    /* Worker 用 _exit() 直接結束，避免把 Master 還沒印出的內容再印一次。 */
    _exit(result == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
}

/*
 * 用途：讀取排隊快照並印出 Server 狀態。讀取快照不增加請求數。
 * phase：狀態標籤，例如「啟動」或「結束」。
 * last_total：上次顯示的累計請求數。若未變化則略過，傳入 NULL 則每次顯示。
 * 回傳值：無。
 */
static void print_queue_status(const char *phase, uint64_t *last_total)
{
    queue_stats_t stats;
    queue_status_t status;
    int result = queue_get_stats(&stats, &status);
    if (result != QUEUE_OK) {
        if (last_total == NULL)
            fprintf(stderr, "[%s] 無法讀取排隊狀態：%s\n", phase, queue_strerror(result));
        return;
    }
    if (last_total != NULL) {
        if (*last_total == stats.total_requests) return;
        *last_total = stats.total_requests;
    }

    /* queue_get_stats 已釋放鎖，終端機輸出不佔用 Queue 的臨界區。 */
    char number[sizeof("#4294967295")];
    snprintf(number, sizeof number, "#%02" PRIu32, status.current_called);
    server_log("[%s] 目前叫號：%s | 等待：%" PRIu32 " 位 | 累計請求：%" PRIu64,
               phase, status.current_called == 0 ? "尚未叫號" : number,
               status.waiting_count, stats.total_requests);
}

/*
 * 用途：接受連線並為每條連線 fork 一個 child，直到收到關閉訊號。
 * listener：master 的非阻塞監聽 socket。
 * wait_mask：pselect 等待時使用的訊號遮罩。
 * 回傳值：0 正常停止，-1 表示監聽或回收程序失敗並設定 errno。
 */
static int accept_clients(int listener, const sigset_t *wait_mask)
{
    uint64_t last_total = 0;
    time_t next_status_check = 0;
    const struct timespec status_timeout = {.tv_sec = STATUS_INTERVAL_SECONDS};
    while (!shutdown_requested) {
        // 檢查 child，把當下已結束的 Worker 都回收掉
        if (reap_children(WNOHANG) == -1) {
            return -1;
        }

        // Master 定期檢查排隊狀態：每次進入接線迴圈時，它會看現在是否到了下一次檢查時間。
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) == 0 && now.tv_sec >= next_status_check) {
            print_queue_status("排隊", &last_total);
            next_status_check = now.tv_sec + STATUS_INTERVAL_SECONDS;
        }

        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(listener, &readable);

        // pselect 會在開始等待連線的同時解除 SIGINT、SIGCHLD 的阻擋，避免漏掉喚醒。
        // 若收到訊號，先執行 handler，再提早返回。
        int ready = pselect(listener + 1, &readable, NULL, NULL, &status_timeout, wait_mask);
        if (ready == -1) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (shutdown_requested) {
            break;
        }
        if (ready == 0) continue;   // 等待逾時

        int client_fd = accept(listener, NULL, NULL);
        if (client_fd == -1) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ||
                errno == ECONNABORTED) {
                continue;
            }
            return -1;
        }

        /* 每條連線由獨立的 child 處理，master 繼續接收下一條連線。 */
        pid_t child = fork();
        if (child == 0) {
            serve_client(client_fd, listener, wait_mask);
        }
        if (child == -1) {
            perror("fork");
        }
        /* master 也要關閉自己的副本，讓 child 關閉時連線能正常結束。 */
        close(client_fd);
    }
    return 0;
}

/*
 * 用途：驗證 port、建立共用狀態及監聽 socket，並管理 server 的啟動與關閉。
 * argc：命令列引數數量，含程式名稱；可選擇提供一個 port。
 * argv：命令列引數陣列，argv[1] 可指定十進位 port。
 * 回傳值：EXIT_SUCCESS 表示正常關閉，EXIT_FAILURE 表示啟動或執行失敗。
 */
int main(int argc, char *argv[])
{
    // === 1. 解析 Port ===
    unsigned long port = DEFAULT_PORT;
    if (argc == 2) {
        char *end;
        errno = 0;
        port = strtoul(argv[1], &end, 10);      // 串轉換成 unsigned long（無號長整數）
        if (argv[1][0] < '0' || argv[1][0] > '9' || *end != '\0' || errno != 0 ||
            port == 0 || port > UINT16_MAX) {
            fprintf(stderr, "Port must be an integer from 1 to 65535.\n");
            return EXIT_FAILURE;
        }
    } else if (argc > 2) {      // 參數量不對
        fprintf(stderr, "Usage: %s [port]\n", argv[0]);
        return EXIT_FAILURE;
    }

    // === 2. 設定 Signal ===
    sigset_t wait_mask;
    if (setup_signals(&wait_mask) == -1) {
        perror("configure signals");
        return EXIT_FAILURE;
    }

    // === 3. 建立 TCP 監聽 Socket ===
    int listener = open_listener((uint16_t)port);
    if (listener == -1) {
        perror("open listener");
        return EXIT_FAILURE;
    }

    // === 4. 建立 Shared Memory ===
    /* 在第一次 fork 前先建立共享記憶體，後續的 child 都會繼承映射。 */
    int queue_result = queue_shm_create();
    if (queue_result != QUEUE_OK) {
        fprintf(stderr, "Failed to initialize shared queue state: %s\n",
                queue_strerror(queue_result));
        close(listener);
        return EXIT_FAILURE;
    }

    server_log("Listening on %s:%lu", listen_address, port);
    print_queue_status("啟動", NULL);
    int exit_status = EXIT_SUCCESS;

    // === 5. 開始接受 Client ===
    if (accept_clients(listener, &wait_mask) == -1) {
        perror("serve connections");
        exit_status = EXIT_FAILURE;
    }

    // === 6. 關閉 Server ===
    close(listener);
    server_log("[關閉] 已停止接受新連線，等待 Worker 結束");

    /* child 可能還在處理請求，全部退出後才能銷毀共用 mutex。 */
    if (reap_children(0) == -1) {
        perror("wait for workers");
        return EXIT_FAILURE;
    }
    print_queue_status("結束", NULL);
    queue_result = queue_shm_destroy();
    if (queue_result != QUEUE_OK) {
        fprintf(stderr, "Failed to release shared queue state: %s\n",
                queue_strerror(queue_result));
        return EXIT_FAILURE;
    }
    server_log("[關閉] 共享排隊狀態已釋放");
    return exit_status;
}
