/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Cross-process plumbing for the forked producer/consumer tests: SCM_RIGHTS
 * fd passing over a socketpair and an exec harness combining both exit codes.
 */

#pragma once

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static inline bool send_with_fds(int sock, const void* data, size_t len,
                                 const int* fds, int nfd) {
    struct iovec iov = {const_cast<void*>(data), len};
    char cbuf[CMSG_SPACE(8 * sizeof(int))] = {};
    struct msghdr msg = {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (nfd > 0) {
        msg.msg_control = cbuf;
        msg.msg_controllen = CMSG_SPACE((size_t)nfd * sizeof(int));
        struct cmsghdr* cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN((size_t)nfd * sizeof(int));
        memcpy(CMSG_DATA(cm), fds, (size_t)nfd * sizeof(int));
    }
    return sendmsg(sock, &msg, 0) == (ssize_t)len;
}

static inline bool recv_with_fds(int sock, void* data, size_t len, int* fds,
                                 int nfd) {
    struct iovec iov = {data, len};
    char cbuf[CMSG_SPACE(8 * sizeof(int))] = {};
    struct msghdr msg = {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    if (recvmsg(sock, &msg, 0) != (ssize_t)len)
        return false;
    for (int i = 0; i < nfd; i++)
        fds[i] = -1;
    for (struct cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm;
         cm = CMSG_NXTHDR(&msg, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            int got = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            for (int i = 0; i < nfd && i < got; i++)
                memcpy(&fds[i], CMSG_DATA(cm) + i * sizeof(int), sizeof(int));
            return true;
        }
    }
    return nfd == 0;
}

static inline bool send_with_fd(int sock, const void* data, size_t len, int fd) {
    return send_with_fds(sock, data, len, &fd, 1);
}

static inline bool recv_with_fd(int sock, void* data, size_t len, int* fd) {
    return recv_with_fds(sock, data, len, fd, 1);
}

/* The peer runs in a fresh process
 * (fork + exec of argv[0] with `child_flag <sockfd>`) rather than a bare
 * forked one. D3DMetal needs that: MTLCompilerService is unreachable across a
 * bare fork, and some framework versions build a Metal pipeline during
 * D3D11CreateDevice — in a forked child that trips
 * "computeFunction must not be nil" and aborts it, leaving the parent waiting
 * on a peer that will never answer (GPTk 1.0 does this).
 *
 * The caller's main() must dispatch `child_flag` before calling this:
 *     if (argc >= 3 && strcmp(argv[1], FLAG) == 0) return child(atoi(argv[2]));
 */
static inline int run_exec_pair(const char* tag, const char* self,
                                const char* child_flag, int (*parent)(int)) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        fprintf(stderr, "%s: socketpair FAILED: %s\n", tag, strerror(errno));
        return 1;
    }
    /* A peer can exit before the first send. Return EPIPE to the caller
     * so the parent can reap the child and report both statuses. */
    const int enabled = 1;
    for (int fd : sv) {
        if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) != 0) {
            fprintf(stderr, "%s: SO_NOSIGPIPE FAILED: %s\n", tag, strerror(errno));
            close(sv[0]);
            close(sv[1]);
            return 1;
        }
    }
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "%s: fork FAILED: %s\n", tag, strerror(errno));
        close(sv[0]);
        close(sv[1]);
        return 1;
    }
    if (pid == 0) {
        close(sv[0]);
        char fdbuf[16];
        snprintf(fdbuf, sizeof(fdbuf), "%d", sv[1]); /* inherited, not CLOEXEC */
        execl(self, self, child_flag, fdbuf, (char*)nullptr);
        fprintf(stderr, "%s: execl peer FAILED: %s\n", tag, strerror(errno));
        _exit(127);
    }
    close(sv[1]);
    int prc = parent(sv[0]);
    close(sv[0]);
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0) {
        fprintf(stderr, "%s: waitpid FAILED: %s\n", tag, strerror(errno));
        return 1;
    }
    if (WIFSIGNALED(status))
        fprintf(stderr, "%s: peer killed by signal %d\n", tag, WTERMSIG(status));
    int crc = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    /* Either side can find an unsupported API. Its peer may then fail
     * because the handshake was interrupted, so the skip wins. */
    if (prc == 77 || crc == 77) {
        fprintf(stderr, "%s: SKIP (parent=%d child=%d)\n", tag, prc, crc);
        return 77;
    }
    if (prc != 0 || crc != 0) {
        fprintf(stderr, "%s: FAIL (parent=%d child=%d)\n", tag, prc, crc);
        return 1;
    }
    return 0;
}
