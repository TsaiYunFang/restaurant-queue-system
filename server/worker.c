#include "worker.h"

#include "protocol.h"

/* docs/spec.md 定義的 status 與 recv_request 回傳碼。 */
enum {
    WORKER_BAD_CRC = 3,
    WORKER_BAD_LENGTH = 4,
    WORKER_INTERNAL_ERROR = 5,
    WORKER_RECV_BAD_CRC = -2,
    WORKER_RECV_BAD_LENGTH = -3
};

int worker_handle_request(int client_fd, QueueState *state)
{
    uint16_t opcode = 0;
    QueueReply reply = {0};

    switch (recv_request(client_fd, &opcode)) {
    case 0:
        if (queue_execute(state, opcode, &reply) == -1) {
            reply = (QueueReply){.status = WORKER_INTERNAL_ERROR};
        }
        break;
    case WORKER_RECV_BAD_CRC:
        reply.status = WORKER_BAD_CRC;
        break;
    case WORKER_RECV_BAD_LENGTH:
        reply.status = WORKER_BAD_LENGTH;
        break;
    default:
        /* I/O 失敗、截斷或超長時，交由呼叫端直接關閉連線。 */
        return 0;
    }

    return send_reply(client_fd, opcode, &reply);
}
