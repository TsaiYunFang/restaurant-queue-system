#ifndef RESTAURANT_SOCKET_UTILS_H
#define RESTAURANT_SOCKET_UTILS_H

#include <stddef.h>

/* 完整收送 len bytes 回傳 0，斷線、逾時或其他錯誤回傳 -1。 */
int send_all(int fd, const void *buf, size_t len);
int recv_all(int fd, void *buf, size_t len);

#endif
