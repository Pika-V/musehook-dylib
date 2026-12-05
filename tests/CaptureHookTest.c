
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void require(int condition, const char *message) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

int main(void) {
    void (*start)(void) = dlsym(RTLD_DEFAULT, "muse_test_start");
    unsigned long (*count)(void) = dlsym(RTLD_DEFAULT, "muse_test_count");
    unsigned int (*calls)(void) = dlsym(RTLD_DEFAULT, "muse_test_calls");
    require(start && count && calls, "test dylib exports");
    start();

    int pipes[2];
    require(pipe(pipes) == 0, "create pipe");
    errno = EDOM;
    require(write(pipes[1], "plain", 5) == 5 && errno == EDOM, "pipe write and errno");
    char pipeData[5];
    errno = ERANGE;
    require(read(pipes[0], pipeData, sizeof(pipeData)) == 5 && errno == ERANGE, "pipe read and errno");
    require(memcmp(pipeData, "plain", 5) == 0, "pipe contents");
    close(pipes[0]);
    close(pipes[1]);
    require(count() == 0, "file IO must not create candidates");
    char invalid;
    require(read(-1, &invalid, 1) == -1 && errno == EBADF, "failed read result");
    require(write(-1, "x", 1) == -1 && errno == EBADF, "failed write result");

    for (int mode = 0; mode < 4; mode++) {
        int sockets[2];
        require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "create sockets");
        char json[512];
        snprintf(json, sizeof(json),
                 "{\"title\":\"mode%d\",\"url\":\"https://unit.example/mode%d.m3u8?sig=a%%2Bb\"}", mode, mode);
        char packet[1024];
        int packetLength = snprintf(packet, sizeof(packet),
                                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s",
                                    strlen(json), json);
        char received[1024] = {0};
        ssize_t sent = 0;
        ssize_t readLength = 0;
        if (mode == 0) {
            sent = write(sockets[0], packet, packetLength);
            readLength = read(sockets[1], received, sizeof(received));
        } else if (mode == 1) {
            sent = send(sockets[0], packet, packetLength, 0);
            readLength = recv(sockets[1], received, sizeof(received), 0);
        } else if (mode == 2) {
            sent = sendto(sockets[0], packet, packetLength, 0, NULL, 0);
            readLength = recvfrom(sockets[1], received, sizeof(received), 0, NULL, NULL);
        } else {
            struct iovec sendVectors[2] = {
                { .iov_base = packet, .iov_len = 19 },
                { .iov_base = packet + 19, .iov_len = packetLength - 19 }
            };
            struct msghdr sendMessage = {0};
            sendMessage.msg_iov = sendVectors;
            sendMessage.msg_iovlen = 2;
            sent = sendmsg(sockets[0], &sendMessage, 0);
            struct iovec recvVectors[2] = {
                { .iov_base = received, .iov_len = 37 },
                { .iov_base = received + 37, .iov_len = sizeof(received) - 37 }
            };
            struct msghdr recvMessage = {0};
            recvMessage.msg_iov = recvVectors;
            recvMessage.msg_iovlen = 2;
            readLength = recvmsg(sockets[1], &recvMessage, 0);
        }
        require(sent == packetLength && readLength == packetLength, "socket IO results");
        require(memcmp(received, packet, packetLength) == 0, "socket payload must be preserved");
        require(count() == (unsigned long)mode + 1, "one deduplicated candidate per socket pair");
        close(sockets[0]);
        close(sockets[1]);
    }
    require(calls() == 0xffu, "all eight IO hooks executed");
    puts("PASS: native IO hooks, stream payloads, deduplication, file IO and errno");
    return 0;
}
