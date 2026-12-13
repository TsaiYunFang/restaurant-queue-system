#include "server_log.h"

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

void server_log(const char *format, ...)
{
    char timestamp[32];
    struct timespec now;
    struct tm local_time;
    int has_time = clock_gettime(CLOCK_REALTIME, &now) == 0 &&
                   localtime_r(&now.tv_sec, &local_time) != NULL &&
                   strftime(timestamp, sizeof timestamp, "%Y-%m-%d %H:%M:%S", &local_time) != 0;

    /* 先組好整行再寫入。行長在 PIPE_BUF 以內，輸出到管線時不同 Worker 的行不會混在一起。 */
    char line[_POSIX_PIPE_BUF];
    int prefix = has_time ? snprintf(line, sizeof line, "[%s.%03ld] ", timestamp, now.tv_nsec / 1000000L)
                          : snprintf(line, sizeof line, "[時間未知] ");
    if (prefix < 0 || (size_t)prefix >= sizeof line - 1) return;

    va_list args;
    va_start(args, format);
    int message = vsnprintf(line + prefix, sizeof line - (size_t)prefix, format, args);
    va_end(args);
    if (message < 0) return;

    size_t length = (size_t)prefix + (size_t)message;
    if (length >= sizeof line) length = sizeof line - 1;
    line[length++] = '\n';

    ssize_t written;
    do {
        written = write(STDOUT_FILENO, line, length);
    } while (written == -1 && errno == EINTR);
}
