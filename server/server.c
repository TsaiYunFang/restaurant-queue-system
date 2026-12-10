#include "worker.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

enum { DEFAULT_PORT = 9000, SOCKET_TIMEOUT_SECONDS = 5 };

static const char listen_address[] = "127.0.0.1";
static volatile sig_atomic_t shutdown_requested;

/*
 * 用途：記錄關閉要求，或以 SIGCHLD 喚醒等待中的 master。
 * signal_number：收到的訊號編號。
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
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener == -1) {
        return -1;
    }

    const int reuse_address = 1;
    const struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr = {.s_addr = inet_addr(listen_address)}
    };
    if (listener >= FD_SETSIZE) {
        close(listener);
        errno = EMFILE;
        return -1;
    }
    if (fcntl(listener, F_SETFL, O_NONBLOCK) == -1 ||
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse_address,
                   sizeof(reuse_address)) == -1 ||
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
 * options：平時傳入 WNOHANG，關閉時傳入 0。
 * 回傳值：0 表示已回收目前可回收的 child，-1 表示 waitpid 失敗。
 */
static int reap_children(int options)
{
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
 * state：共用排隊狀態。
 * wait_mask：child 恢復執行時使用的訊號遮罩。
 */
static void serve_client(int client_fd, int listener, QueueState *state,
                         const sigset_t *wait_mask)
{
    close(listener);

    /* 終端機的 Ctrl-C 可能同時送到兩個程序，由 master 負責關閉流程。 */
    struct sigaction ignore_interrupt = {.sa_handler = SIG_IGN};
    sigemptyset(&ignore_interrupt.sa_mask);
    const struct timeval timeout = {.tv_sec = SOCKET_TIMEOUT_SECONDS};
    int flags = fcntl(client_fd, F_GETFL);
    if (flags == -1 || sigaction(SIGINT, &ignore_interrupt, NULL) == -1 ||
        sigprocmask(SIG_SETMASK, wait_mask, NULL) == -1 ||
        fcntl(client_fd, F_SETFL, flags & ~O_NONBLOCK) == -1 ||
        setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == -1 ||
        setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == -1) {
        perror("configure client socket");
        close(client_fd);
        _exit(EXIT_FAILURE);
    }

    int result = worker_handle_request(client_fd, state);
    close(client_fd);
    _exit(result == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
}

/*
 * 用途：接受連線並為每條連線 fork 一個 child，直到收到關閉訊號。
 * listener：master 的非阻塞監聽 socket。
 * state：共用排隊狀態。
 * wait_mask：pselect 等待時使用的訊號遮罩。
 * 回傳值：0 正常停止，-1 表示監聽或回收程序失敗並設定 errno。
 */
static int accept_clients(int listener, QueueState *state, const sigset_t *wait_mask)
{
    while (!shutdown_requested) {
        if (reap_children(WNOHANG) == -1) {
            return -1;
        }

        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(listener, &readable);
        /* 原子地解除訊號阻擋並等待，避免檢查旗標後漏掉喚醒。 */
        if (pselect(listener + 1, &readable, NULL, NULL, NULL, wait_mask) == -1) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (shutdown_requested) {
            break;
        }

        int client_fd = accept(listener, NULL, NULL);
        if (client_fd == -1) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ||
                errno == ECONNABORTED) {
                continue;
            }
            return -1;
        }

        pid_t child = fork();
        if (child == 0) {
            serve_client(client_fd, listener, state, wait_mask);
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
    unsigned long port = DEFAULT_PORT;
    if (argc == 2) {
        char *end;
        errno = 0;
        port = strtoul(argv[1], &end, 10);
        if (argv[1][0] < '0' || argv[1][0] > '9' || *end != '\0' || errno != 0 ||
            port == 0 || port > UINT16_MAX) {
            fprintf(stderr, "Port must be an integer from 1 to 65535.\n");
            return EXIT_FAILURE;
        }
    } else if (argc > 2) {
        fprintf(stderr, "Usage: %s [port]\n", argv[0]);
        return EXIT_FAILURE;
    }

    sigset_t wait_mask;
    if (setup_signals(&wait_mask) == -1) {
        perror("configure signals");
        return EXIT_FAILURE;
    }
    int listener = open_listener((uint16_t)port);
    if (listener == -1) {
        perror("open listener");
        return EXIT_FAILURE;
    }
    QueueState *state = queue_init();
    if (state == NULL) {
        fprintf(stderr, "Failed to initialize shared queue state.\n");
        close(listener);
        return EXIT_FAILURE;
    }

    printf("Listening on %s:%lu\n", listen_address, port);
    fflush(stdout);
    int exit_status = EXIT_SUCCESS;
    if (accept_clients(listener, state, &wait_mask) == -1) {
        perror("serve connections");
        exit_status = EXIT_FAILURE;
    }
    close(listener);

    /* child 可能還在處理請求，全部退出後才能銷毀共用 mutex。 */
    if (reap_children(0) == -1) {
        perror("wait for workers");
        return EXIT_FAILURE;
    }
    queue_destroy(state);
    return exit_status;
}
