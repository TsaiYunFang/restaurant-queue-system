#ifndef RESTAURANT_PROTOCOL_H
#define RESTAURANT_PROTOCOL_H

#include <stdint.h>

enum { OP_TAKE = 1, OP_QUERY = 2, OP_CALL = 3, OP_STATS = 4 };
enum {
    ST_OK = 0, ST_EMPTY = 1, ST_BAD_OPCODE = 2,
    ST_BAD_CRC = 3, ST_BAD_LENGTH = 4, ST_INTERNAL_ERROR = 5
};

typedef struct {
    uint32_t status, ticket, current, waiting, total_requests;
} QueueReply;

/* 0 成功，-1 收送失敗、逾時或截斷，-4 超長。由呼叫端關閉 socket。
 * -2 CRC 錯誤、-3 長度不符但未超限時，仍提供原 opcode 供 Worker 回覆。 */
int send_request(int fd, uint16_t opcode);
int recv_request(int fd, uint16_t *opcode);
int send_reply(int fd, uint16_t opcode, const QueueReply *reply);
int recv_reply(int fd, uint16_t *opcode, QueueReply *reply);

#endif
