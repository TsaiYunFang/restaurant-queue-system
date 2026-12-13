/*
 * tests/fault_test.c — 錯誤封包系統測試（D 負責）
 *
 * 對正在執行的 Server 測試 CRC、opcode、長度、截斷、斷線及後續服務。
 * 用法：./bin/fault_test <host> <port>
 * 回傳值：0 = 全部通過，1 = 有失敗
 */
#include "protocol.h"
#include "crc32.h"
#include "socket_utils.h"

#include <errno.h>
#include <netdb.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

enum {
    CLIENT_TIMEOUT_SEC = 8,
    MAX_BODY_SIZE = 32,
    RC_CONNECT_FAIL = -9,
    RC_CLOSE_ERROR = -1,
    RC_CLOSE_EOF = 0,
    RC_CLOSE_DATA = 1
};

static const char *g_host;
static const char *g_port;
static int g_failed;

static const char *status_name(uint32_t status)
{
    switch (status) {
    case ST_OK:             return "OK";
    case ST_EMPTY:          return "EMPTY";
    case ST_BAD_OPCODE:     return "BAD_OPCODE";
    case ST_BAD_CRC:        return "BAD_CRC";
    case ST_BAD_LENGTH:     return "BAD_LENGTH";
    case ST_INTERNAL_ERROR: return "INTERNAL_ERROR";
    default:                return "?";
    }
}

static double now_sec(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == -1)
        return -1.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int connect_server(void)
{
    struct addrinfo hints, *res, *p;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(g_host, g_port, &hints, &res) != 0)
        return -1;

    int fd = -1;
    for (p = res; p != NULL; p = p->ai_next) {
        fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0)
            continue;

        struct timeval timeout = {CLIENT_TIMEOUT_SEC, 0};
        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == -1 ||
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) == -1 ||
            connect(fd, p->ai_addr, p->ai_addrlen) == -1) {
            close(fd);
            fd = -1;
            continue;
        }
        break;
    }
    freeaddrinfo(res);
    return fd;
}

static void put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value >> 24);
    p[1] = (uint8_t)(value >> 16);
    p[2] = (uint8_t)(value >> 8);
    p[3] = (uint8_t)value;
}

/* CRC covers the six-byte prefix and the bytes actually sent as the body. */
static size_t build_packet(uint8_t *out, uint16_t opcode, uint32_t body_len,
                           const uint8_t *body, size_t real_body, uint32_t crc_xor)
{
    uint8_t prefix[6 + MAX_BODY_SIZE];
    if (real_body > MAX_BODY_SIZE || (real_body > 0 && body == NULL))
        return 0;

    put32(prefix, body_len);
    prefix[4] = (uint8_t)(opcode >> 8);
    prefix[5] = (uint8_t)opcode;
    if (real_body > 0)
        memcpy(prefix + 6, body, real_body);

    uint32_t crc = crc32_update(0, prefix, 6);
    if (real_body > 0)
        crc = crc32_update(crc, prefix + 6, real_body);
    crc ^= crc_xor;

    memcpy(out, prefix, 6);
    put32(out + 6, crc);
    if (real_body > 0)
        memcpy(out + 10, prefix + 6, real_body);
    return 10 + real_body;
}

/* Returns 0 for a valid reply, or a protocol/I/O error from the shared library. */
static int send_raw(const uint8_t *raw, size_t len, uint16_t *opcode,
                    QueueReply *reply)
{
    int fd = connect_server();
    if (fd < 0)
        return RC_CONNECT_FAIL;

    int rc = send_all(fd, raw, len);
    if (rc == 0)
        rc = recv_reply(fd, opcode, reply);
    close(fd);
    return rc;
}

/* Distinguish an actual orderly close (recv == 0) from bad data or timeout. */
static int send_and_wait_for_eof(const uint8_t *raw, size_t len, double *elapsed)
{
    int fd = connect_server();
    if (fd < 0) {
        *elapsed = 0.0;
        return RC_CONNECT_FAIL;
    }

    double start = now_sec();
    int result = RC_CLOSE_ERROR;
    if (start >= 0.0 && send_all(fd, raw, len) == 0) {
        uint8_t byte;
        ssize_t received;
        do {
            received = recv(fd, &byte, sizeof byte, 0);
        } while (received < 0 && errno == EINTR);

        if (received == 0)
            result = RC_CLOSE_EOF;
        else if (received > 0)
            result = RC_CLOSE_DATA;
    }

    double end = now_sec();
    *elapsed = (start >= 0.0 && end >= start) ? end - start : 0.0;
    close(fd);
    return result;
}

static bool query_state(QueueReply *reply)
{
    uint8_t raw[10];
    uint16_t opcode = 0;
    size_t len = build_packet(raw, OP_QUERY, 0, NULL, 0, 0);
    return len > 0 &&
           send_raw(raw, len, &opcode, reply) == 0 &&
           opcode == OP_QUERY &&
           reply->status == ST_OK;
}

static void check(const char *id, bool passed, const char *detail)
{
    printf("[%s] %-58s %s\n", id, detail, passed ? "PASS" : "FAIL");
    if (!passed)
        g_failed++;
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "用法：%s <host> <port>\n例：  %s 127.0.0.1 9000\n",
                argv[0], argv[0]);
        return 1;
    }
    g_host = argv[1];
    g_port = argv[2];
    signal(SIGPIPE, SIG_IGN);
    printf("Fault test -> %s:%s\n\n", g_host, g_port);

    QueueReply before, after, reply;
    if (!query_state(&before)) {
        fprintf(stderr, "無法連線或查詢失敗，請先啟動 ./bin/server %s\n", g_port);
        return 1;
    }

    uint8_t raw[64];
    char detail[160];
    uint16_t opcode = 0;
    size_t len;
    int rc;
    double elapsed;

    /* F1: bad CRC is rejected and must not change queue state. */
    len = build_packet(raw, OP_TAKE, 0, NULL, 0, 1);
    rc = len > 0 ? send_raw(raw, len, &opcode, &reply) : -1;
    snprintf(detail, sizeof detail, "bad CRC: status=%u (%s), opcode=%u",
             rc == 0 ? reply.status : 0,
             rc == 0 ? status_name(reply.status) : "no valid reply", opcode);
    check("F1", rc == 0 && reply.status == ST_BAD_CRC && opcode == OP_TAKE, detail);

    bool state_unchanged = query_state(&after) &&
                           after.current == before.current &&
                           after.waiting == before.waiting;
    snprintf(detail, sizeof detail, "bad CRC leaves current/waiting unchanged: %u/%u -> %u/%u",
             before.current, before.waiting,
             state_unchanged ? after.current : 0,
             state_unchanged ? after.waiting : 0);
    check("F1", state_unchanged, detail);

    /* F2: a valid packet with an unknown opcode returns BAD_OPCODE. */
    len = build_packet(raw, 99, 0, NULL, 0, 0);
    rc = len > 0 ? send_raw(raw, len, &opcode, &reply) : -1;
    snprintf(detail, sizeof detail, "unknown opcode 99: status=%u (%s), opcode=%u",
             rc == 0 ? reply.status : 0,
             rc == 0 ? status_name(reply.status) : "no valid reply", opcode);
    check("F2", rc == 0 && reply.status == ST_BAD_OPCODE && opcode == 99, detail);

    /* F3: a CRC-valid request with a safe but invalid body length returns BAD_LENGTH. */
    const uint8_t four_bytes[4] = {0, 0, 0, 0};
    len = build_packet(raw, OP_QUERY, sizeof four_bytes, four_bytes,
                       sizeof four_bytes, 0);
    rc = len > 0 ? send_raw(raw, len, &opcode, &reply) : -1;
    snprintf(detail, sizeof detail, "body_len=4: status=%u (%s), opcode=%u",
             rc == 0 ? reply.status : 0,
             rc == 0 ? status_name(reply.status) : "no valid reply", opcode);
    check("F3", rc == 0 && reply.status == ST_BAD_LENGTH && opcode == OP_QUERY, detail);

    /* F4: oversized lengths must be closed immediately, without a reply. */
    len = build_packet(raw, OP_QUERY, 100000, NULL, 0, 0);
    rc = len > 0 ? send_and_wait_for_eof(raw, len, &elapsed) : RC_CLOSE_ERROR;
    snprintf(detail, sizeof detail, "body_len=100000: %s after %.2f s",
             rc == RC_CLOSE_EOF ? "EOF, no reply" :
             rc == RC_CLOSE_DATA ? "unexpected data" : "no orderly close",
             elapsed);
    check("F4", rc == RC_CLOSE_EOF && elapsed < 4.5, detail);

    /* F5: an incomplete header should be closed after the server receive timeout. */
    len = build_packet(raw, OP_TAKE, 0, NULL, 0, 0);
    rc = len > 0 ? send_and_wait_for_eof(raw, 5, &elapsed) : RC_CLOSE_ERROR;
    snprintf(detail, sizeof detail, "5-byte truncated header: %s after %.2f s",
             rc == RC_CLOSE_EOF ? "EOF" :
             rc == RC_CLOSE_DATA ? "unexpected data" : "no orderly close",
             elapsed);
    check("F5", rc == RC_CLOSE_EOF && elapsed >= 3.0 &&
                elapsed < CLIENT_TIMEOUT_SEC - 0.5, detail);

    /* F6: disconnecting without a request must not stop the server. */
    int fd = connect_server();
    if (fd >= 0)
        close(fd);
    bool still_serving = fd >= 0 && query_state(&after);
    check("F6", still_serving, "connect then close: server still accepts valid requests");

    /* F7: a valid request still succeeds after all fault cases. */
    len = build_packet(raw, OP_TAKE, 0, NULL, 0, 0);
    rc = len > 0 ? send_raw(raw, len, &opcode, &reply) : -1;
    snprintf(detail, sizeof detail, "valid TAKE after faults: status=%u (%s), ticket #%u",
             rc == 0 ? reply.status : 0,
             rc == 0 ? status_name(reply.status) : "no valid reply",
             rc == 0 ? reply.ticket : 0);
    check("F7", rc == 0 && reply.status == ST_OK && opcode == OP_TAKE, detail);

    if (g_failed == 0)
        printf("\nRESULT: PASS\n");
    else
        printf("\nRESULT: FAIL (%d)\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}
