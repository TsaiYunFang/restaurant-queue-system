#include "protocol.h"
#include "crc32.h"
#include "socket_utils.h"

#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void test_packets(int tx, int rx)
{
    /* 獨立計算的取號封包，避免收送兩端同時寫錯仍通過測試。 */
    const uint8_t take[] = {0,0,0,0, 0,1, 0xc6,0xc5,0x91,0x35};
    uint8_t packet[30];
    uint16_t op = 0;
    assert(send_request(tx, OP_TAKE) == 0);
    assert(recv_all(rx, packet, sizeof take) == 0);
    assert(memcmp(take, packet, sizeof take) == 0);
    assert(send_all(tx, take, 3) == 0);
    assert(send_all(tx, take + 3, sizeof take - 3) == 0);
    assert(recv_request(rx, &op) == 0 && op == OP_TAKE);

    QueueReply sent = {ST_OK, 0x01020304, 9, 12, UINT32_MAX}, got;
    assert(send_reply(tx, OP_QUERY, &sent) == 0);
    assert(recv_reply(rx, &op, &got) == 0 && op == OP_QUERY);
    assert(got.status == ST_OK && got.ticket == sent.ticket && got.current == 9);
    assert(got.waiting == 12 && got.total_requests == UINT32_MAX);
    puts("PASS  request / reply / big-endian");

    packet[6] ^= 1;
    op = 0;
    assert(send_all(tx, packet, sizeof take) == 0);
    assert(recv_request(rx, &op) == -2 && op == OP_TAKE);

    assert(send_reply(tx, OP_CALL, &sent) == 0);
    assert(recv_all(rx, packet, sizeof packet) == 0);
    packet[29] ^= 1;
    assert(send_all(tx, packet, sizeof packet) == 0);
    assert(recv_reply(rx, &op, &got) == -2);
    puts("PASS  CRC errors / original opcode");

    /* 交換請求與回應，產生 CRC 正確、長度不符的完整封包。 */
    op = 0;
    assert(send_reply(tx, 0xabcd, &sent) == 0);
    assert(recv_request(rx, &op) == -3 && op == 0xabcd);
    assert(send_request(tx, OP_STATS) == 0);
    assert(recv_reply(rx, &op, &got) == -3);

    const uint8_t oversized[10] = {0,0,0,21};
    assert(send_all(tx, oversized, sizeof oversized) == 0);
    assert(recv_request(rx, &op) == -4);
    puts("PASS  length errors / original opcode / oversized");
}

static void test_truncated(size_t size)
{
    int fd[2];
    uint16_t op;
    const uint8_t partial[] = {0,0,0,2, 0,1, 0,0,0,0, 42};
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    assert(send_all(fd[0], partial, size) == 0);
    close(fd[0]);
    assert(recv_request(fd[1], &op) == -1);
    assert(send_request(fd[1], OP_TAKE) == -1);
    close(fd[1]);
}

int main(void)
{
    alarm(5);
    assert(crc32_update(0, "123456789", 9) == 0xCBF43926u);
    puts("PASS  CRC-32/ISO-HDLC");
    int fd[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    test_packets(fd[0], fd[1]);
    close(fd[0]);
    close(fd[1]);
    test_truncated(5);
    test_truncated(11);
    puts("PASS  truncated header / truncated body / disconnect");
    return 0;
}
