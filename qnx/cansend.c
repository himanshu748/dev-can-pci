/*
 * cansend: Send a CAN frame through /dev/can* (strictly via POSIX write()).
 * Usage: cansend /dev/can0 <hex_id>[#data_hex | #R<dlc>] [-e]
 *   Examples:
 *     cansend /dev/can0 123#DEADBEEF
 *     cansend /dev/can0 18DAF110#02010D -e
 *     cansend /dev/can0 3A5#R4
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "can_abi.h"

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "Usage: cansend </dev/canN> <hex_id>#<hex_data|R<dlc>> [-e]\n");
        return 1;
    }

    const char *dev = argv[1];
    const char *spec = argv[2];
    int force_eff = (argc >= 4 && strcmp(argv[3], "-e") == 0);

    const char *hash = strchr(spec, '#');
    if (!hash) {
        fprintf(stderr, "Invalid frame spec '%s' (expected <id>#<data>)\n", spec);
        return 1;
    }

    char id_buf[16];
    size_t id_len = (size_t)(hash - spec);
    if (id_len == 0 || id_len >= sizeof id_buf) {
        fprintf(stderr, "Invalid CAN ID\n");
        return 1;
    }
    memcpy(id_buf, spec, id_len);
    id_buf[id_len] = '\0';

    char *endp = NULL;
    unsigned long id = strtoul(id_buf, &endp, 16);
    if (!endp || *endp != '\0') {
        fprintf(stderr, "Invalid hex CAN ID '%s'\n", id_buf);
        return 1;
    }

    struct can_frame_qnx frame;
    memset(&frame, 0, sizeof frame);
    frame.id = (uint32_t)id;
    if (force_eff || id_len > 3 || id > CAN_SFF_MAX_ID) {
        frame.flags |= CAN_FLAG_EFF;
    }

    const char *payload = hash + 1;
    if (payload[0] == 'R' || payload[0] == 'r') {
        frame.flags |= CAN_FLAG_RTR;
        frame.dlc = (uint8_t)strtoul(payload + 1, NULL, 10);
    } else {
        size_t plen = strlen(payload);
        if ((plen % 2) != 0 || plen / 2 > CAN_MAX_DLC) {
            fprintf(stderr, "Invalid hex payload '%s' (even hex digits, max 8 bytes)\n", payload);
            return 1;
        }
        frame.dlc = (uint8_t)(plen / 2);
        for (uint8_t i = 0; i < frame.dlc; i++) {
            int hi = hex_nibble(payload[i * 2]);
            int lo = hex_nibble(payload[i * 2 + 1]);
            if (hi < 0 || lo < 0) {
                fprintf(stderr, "Invalid hex byte in payload\n");
                return 1;
            }
            frame.data[i] = (uint8_t)((hi << 4) | lo);
        }
    }

    int fd = open(dev, O_WRONLY);
    if (fd < 0) {
        perror(dev);
        return 1;
    }

    ssize_t wr = write(fd, &frame, sizeof frame);
    if (wr != (ssize_t)sizeof frame) {
        fprintf(stderr, "write(%s) failed: %s (errno=%d)\n", dev, strerror(errno), errno);
        close(fd);
        return 1;
    }

    close(fd);
    printf("TX %s %s 0x%X [%u]%s\n", dev,
           (frame.flags & CAN_FLAG_EFF) ? "EFF" : "SFF",
           frame.id, frame.dlc,
           (frame.flags & CAN_FLAG_RTR) ? " RTR" : "");
    return 0;
}
