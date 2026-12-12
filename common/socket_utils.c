#include "socket_utils.h"

#include <errno.h>
#include <sys/socket.h>

int send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        /* 對端已關閉時回報錯誤，避免 SIGPIPE 終止程序。 */
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += n;
        len -= n;
    }
    return 0;
}

int recv_all(int fd, void *buf, size_t len)
{
    char *p = buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)  /* 包含尚未收完就遇到 EOF */
            return -1;
        p += n;
        len -= n;
    }
    return 0;
}
