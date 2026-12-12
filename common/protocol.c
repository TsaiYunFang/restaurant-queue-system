#include "protocol.h"
#include "crc32.h"
#include "socket_utils.h"

#include <arpa/inet.h>
#include <string.h>

/* Header: body_len(4) | opcode(2) | crc32(4)，皆為 big-endian。 */
enum { CRC_OFFSET = 6, HEADER_LEN = 10, REPLY_LEN = 20 };

/* CRC 與 Body 起點未必對齊 uint32_t，用 memcpy 存取。 */
static void put32(uint8_t *p, uint32_t value)
{
    value = htonl(value);
    memcpy(p, &value, sizeof value);
}

static uint32_t get32(const uint8_t *p)
{
    uint32_t value;
    memcpy(&value, p, sizeof value);
    return ntohl(value);
}

static uint32_t packet_crc(const uint8_t *packet, uint32_t len)
{
    uint32_t crc = crc32_update(0, packet, CRC_OFFSET);
    return crc32_update(crc, packet + HEADER_LEN, len);
}

static int send_packet(int fd, uint16_t opcode, const QueueReply *reply)
{
    uint8_t packet[HEADER_LEN + REPLY_LEN];
    uint32_t len = reply ? REPLY_LEN : 0;
    put32(packet, len);
    opcode = htons(opcode);
    memcpy(packet + 4, &opcode, sizeof opcode);
    if (reply) {
        uint8_t *body = packet + HEADER_LEN;
        put32(body, reply->status);
        put32(body + 4, reply->ticket);
        put32(body + 8, reply->current);
        put32(body + 12, reply->waiting);
        put32(body + 16, reply->total_requests);
    }
    put32(packet + CRC_OFFSET, packet_crc(packet, len));
    return send_all(fd, packet, HEADER_LEN + len);
}

static int recv_packet(int fd, uint16_t *opcode, QueueReply *reply)
{
    uint8_t packet[HEADER_LEN + REPLY_LEN];
    if (recv_all(fd, packet, HEADER_LEN) < 0)
        return -1;

    uint32_t len = get32(packet);
    if (len > REPLY_LEN)
        return -4;
    const uint32_t expected = reply ? REPLY_LEN : 0;
    uint8_t *body = packet + HEADER_LEN;
    if (recv_all(fd, body, len) < 0)
        return -1;

    /* 完整收完安全範圍內的封包才可回覆。未知指令交給 Worker 判斷。 */
    uint16_t wire_opcode;
    memcpy(&wire_opcode, packet + 4, sizeof wire_opcode);
    *opcode = ntohs(wire_opcode);
    if (len != expected)
        return -3;
    if (packet_crc(packet, len) != get32(packet + CRC_OFFSET))
        return -2;

    if (reply) {
        reply->status = get32(body);
        reply->ticket = get32(body + 4);
        reply->current = get32(body + 8);
        reply->waiting = get32(body + 12);
        reply->total_requests = get32(body + 16);
    }
    return 0;
}

int send_request(int fd, uint16_t opcode)
{
    return send_packet(fd, opcode, NULL);
}

int recv_request(int fd, uint16_t *opcode)
{
    return recv_packet(fd, opcode, NULL);
}

int send_reply(int fd, uint16_t opcode, const QueueReply *reply)
{
    return send_packet(fd, opcode, reply);
}

int recv_reply(int fd, uint16_t *opcode, QueueReply *reply)
{
    return recv_packet(fd, opcode, reply);
}
