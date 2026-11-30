/*
 * candump: Stream received CAN frames from /dev/can* (strictly via POSIX read()).
 * Usage: candump [/dev/can0] [-n count]
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "can_abi.h"

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

int main(int argc, char **argv)
{
    const char *dev = "/dev/can0";
    long limit = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            limit = strtol(argv[++i], NULL, 10);
        } else if (argv[i][0] == '/') {
            dev = argv[i];
        } else {
            fprintf(stderr, "Usage: candump [/dev/canN] [-n count]\n");
            return 1;
        }
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    int fd = open(dev, O_RDONLY);
    if (fd < 0) {
        perror(dev);
        return 1;
    }

    long received = 0;
    while (!g_stop && (limit < 0 || received < limit)) {
        struct can_frame_qnx fr;
        ssize_t n = read(fd, &fr, sizeof fr);
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("read");
            break;
        }
        if ((size_t)n < sizeof fr) continue;

        printf("%s #%u t=%llu.%06llus %s %0*X [%u]",
               dev, fr.seq,
               (unsigned long long)(fr.timestamp_ns / 1000000000ULL),
               (unsigned long long)((fr.timestamp_ns % 1000000000ULL) / 1000ULL),
               (fr.flags & CAN_FLAG_EFF) ? "EFF" : "SFF",
               (fr.flags & CAN_FLAG_EFF) ? 8 : 3,
               fr.id, fr.dlc);
        if (fr.flags & CAN_FLAG_RTR) {
            printf(" RTR");
        } else {
            for (uint8_t i = 0; i < fr.dlc; i++) {
                printf(" %02X", fr.data[i]);
            }
        }
        printf("\n");
        fflush(stdout);
        received++;
    }

    close(fd);
    return 0;
}
