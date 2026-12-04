/*
 * fdsetsizetest - check that socket descriptors select() can't handle
 * (>= FD_SETSIZE) are refused cleanly instead of being passed to FD_SET(),
 * which would write past the fd_set.
 *
 * Built with -D_FORTIFY_SOURCE=2 -O2, glibc aborts on such an FD_SET();
 * without it, memory is silently corrupted.
 *
 * Exits with 77 (skipped) on Windows, where fd_set is not a bitmask, and
 * when the descriptor limit can't be raised above FD_SETSIZE.
 */

#include <stdio.h>
#include <rfb/rfb.h>
#include <rfb/rfbclient.h>

#define SKIP_RETURN_CODE 77

#ifdef WIN32

int main(int argc, char **argv)
{
    printf("fdsetsizetest: skipped, fd_set is not a bitmask on Windows\n");
    return SKIP_RETURN_CODE;
}

#else

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>

static int fillers[FD_SETSIZE];
static int numFillers = 0;
static int failures = 0;

#define CHECK(cond, msg) do { \
        if (cond) { \
            printf("PASS: %s\n", msg); \
        } else { \
            printf("FAIL: %s\n", msg); \
            ++failures; \
        } \
    } while (0)

/* Occupy every free descriptor below FD_SETSIZE, so that the next one
   handed out is >= FD_SETSIZE. */
static rfbBool fillDescriptors(void)
{
    int base = open("/dev/null", O_RDONLY);
    if (base < 0 || base >= FD_SETSIZE)
        return FALSE;
    fillers[numFillers++] = base;
    for (;;) {
        int fd = dup(base);
        if (fd < 0)
            return FALSE;
        if (fd >= FD_SETSIZE) {
            close(fd);
            return TRUE;
        }
        fillers[numFillers++] = fd;
    }
}

static void releaseDescriptors(void)
{
    while (numFillers > 0)
        close(fillers[--numFillers]);
}

static int localPort(int sock)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    if (getsockname(sock, (struct sockaddr *)&addr, &len) < 0)
        return -1;
    return ntohs(addr.sin_port);
}

static int listenLoopback(void)
{
    struct sockaddr_in addr;
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0)
        return -1;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(sock, 8) < 0) {
        close(sock);
        return -1;
    }
    return sock;
}

static int findFreePort(void)
{
    int sock = listenLoopback();
    int port;
    if (sock < 0)
        return -1;
    port = localPort(sock);
    close(sock);
    return port;
}

/* plain blocking connect with a receive timeout, independent of the library */
static int connectLoopback(int port)
{
    struct sockaddr_in addr;
    struct timeval tv = { 5, 0 };
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0)
        return -1;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(sock);
        return -1;
    }
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return sock;
}

/* read exactly len bytes; returns the number read, 0 on EOF, -1 on error/timeout */
static int readExact(int sock, char *buf, int len)
{
    int total = 0;
    while (total < len) {
        int n = recv(sock, buf + total, len - total, 0);
        if (n == 0)
            return total;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        total += n;
    }
    return total;
}

static void processEvents(rfbScreenInfoPtr screen, int rounds)
{
    while (rounds-- > 0)
        rfbProcessEvents(screen, 10000);
}

static int countClients(rfbScreenInfoPtr screen)
{
    int count = 0;
    rfbClientPtr cl;
    rfbClientIteratorPtr it = rfbGetClientIterator(screen);
    while ((cl = rfbClientIteratorNext(it)) != NULL)
        ++count;
    rfbReleaseClientIterator(it);
    return count;
}

int main(int argc, char **argv)
{
    struct rlimit rlim;
    const rlim_t needed = FD_SETSIZE + 64;
    rfbScreenInfoPtr screen;
    rfbClient *client;
    int port, listenSock, sockA, sockB, i, n;
    rfbSocket sock;
    char buf[64];

    signal(SIGPIPE, SIG_IGN);

    if (getrlimit(RLIMIT_NOFILE, &rlim) < 0) {
        printf("fdsetsizetest: skipped, getrlimit() failed\n");
        return SKIP_RETURN_CODE;
    }
    if (rlim.rlim_cur != RLIM_INFINITY && rlim.rlim_cur < needed) {
        if (rlim.rlim_max != RLIM_INFINITY && rlim.rlim_max < needed) {
            printf("fdsetsizetest: skipped, descriptor limit %lu can't be raised above FD_SETSIZE (%d)\n",
                   (unsigned long)rlim.rlim_max, (int)FD_SETSIZE);
            return SKIP_RETURN_CODE;
        }
        rlim.rlim_cur = needed;
        if (setrlimit(RLIMIT_NOFILE, &rlim) < 0) {
            printf("fdsetsizetest: skipped, setrlimit() failed: %s\n", strerror(errno));
            return SKIP_RETURN_CODE;
        }
    }

    /* server on a free port, with one client connected while descriptors are low */
    port = findFreePort();
    if (port <= 0) {
        printf("FAIL: no free port\n");
        return 1;
    }
    screen = rfbGetScreen(&argc, argv, 32, 32, 8, 3, 4);
    if (!screen)
        return 1;
    screen->frameBuffer = calloc(32 * 32, 4);
    screen->port = port;
    screen->ipv6port = 0;
    /* the open fd count deliberately exceeds the default quota below */
    screen->fdQuota = 1.0f;
    rfbInitServer(screen);
    if (screen->listenSock == RFB_INVALID_SOCKET) {
        printf("FAIL: server could not listen on port %d\n", port);
        return 1;
    }

    sockA = connectLoopback(port);
    for (i = 0; i < 100 && countClients(screen) == 0; ++i)
        processEvents(screen, 1);
    n = sockA >= 0 ? readExact(sockA, buf, sz_rfbProtocolVersionMsg) : -1;
    CHECK(n == sz_rfbProtocolVersionMsg && strncmp(buf, "RFB ", 4) == 0,
          "server accepts a client with a low descriptor");

    listenSock = listenLoopback();
    if (listenSock < 0) {
        printf("FAIL: no loopback listener\n");
        return 1;
    }

    if (!fillDescriptors()) {
        releaseDescriptors();
        printf("fdsetsizetest: skipped, could not occupy all descriptors below FD_SETSIZE\n");
        return SKIP_RETURN_CODE;
    }
    printf("occupied descriptors up to %d, next one is >= FD_SETSIZE (%d)\n",
           fillers[numFillers - 1], (int)FD_SETSIZE);

    /* (a) libvncclient refuses to connect with a descriptor >= FD_SETSIZE */
    sock = ConnectClientToTcpAddrWithTimeout(htonl(INADDR_LOOPBACK), localPort(listenSock), 5);
    CHECK(sock == RFB_INVALID_SOCKET, "ConnectClientToTcpAddrWithTimeout() fails cleanly");
    if (sock != RFB_INVALID_SOCKET)
        close(sock);

    sock = ConnectClientToTcpAddr6WithTimeout("127.0.0.1", localPort(listenSock), 5);
    CHECK(sock == RFB_INVALID_SOCKET, "ConnectClientToTcpAddr6WithTimeout() fails cleanly");
    if (sock != RFB_INVALID_SOCKET)
        close(sock);

    /* ...and its default wait refuses a high socket set from outside */
    client = rfbGetClient(8, 3, 4);
    client->sock = dup(fillers[0]);
    CHECK(client->sock >= FD_SETSIZE && WaitForMessage(client, 1000) < 0,
          "WaitForMessage() on a descriptor >= FD_SETSIZE fails cleanly");
    close(client->sock);
    client->sock = RFB_INVALID_SOCKET;
    rfbClientCleanup(client);

    /* (b) the server refuses a new client whose descriptor would be >= FD_SETSIZE */
    sockB = connectLoopback(port);
    processEvents(screen, 20);
    n = sockB >= 0 ? readExact(sockB, buf, sz_rfbProtocolVersionMsg) : -1;
    CHECK(n == 0 || (n < 0 && errno == ECONNRESET),
          "server closes a client with a descriptor >= FD_SETSIZE");
    CHECK(countClients(screen) == 1, "server keeps only the existing client");

    releaseDescriptors();

    /* ...and keeps serving the existing client */
    n = -1;
    snprintf(buf, sizeof(buf), rfbProtocolVersionFormat, 3, 8);
    if (sockA >= 0 && send(sockA, buf, sz_rfbProtocolVersionMsg, 0) == sz_rfbProtocolVersionMsg) {
        processEvents(screen, 20);
        n = readExact(sockA, buf, 2);
    }
    CHECK(n == 2 && buf[0] > 0, "server keeps serving the existing client");

    if (sockA >= 0)
        close(sockA);
    if (sockB >= 0)
        close(sockB);
    close(listenSock);
    processEvents(screen, 5);
    rfbShutdownServer(screen, TRUE);
    free(screen->frameBuffer);
    rfbScreenCleanup(screen);

    printf("fdsetsizetest: %s\n", failures ? "FAILED" : "passed");
    return failures ? 1 : 0;
}

#endif
