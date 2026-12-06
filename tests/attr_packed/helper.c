#include <stdint.h>
#include <stddef.h>

struct __attribute__((packed)) c_packet {
    uint8_t tag;
    uint32_t id;
    uint64_t seq;
    uint8_t bytes[4];
};

int check_c_packet(struct c_packet *p)
{
    if (sizeof(struct c_packet) != 17)
        return 1;
    if (p->tag != 0x5A || p->id != 0x12345678U ||
        p->seq != 0x1122334455667788ULL)
        return 2;
    if (p->bytes[0] != 10 || p->bytes[3] != 40)
        return 3;
    p->id += 1;
    p->seq += 2;
    return 0;
}
