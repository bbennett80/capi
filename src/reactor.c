#define _POSIX_C_SOURCE 200809L
#include "internal.h"
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <unistd.h>

#if defined(__linux__) && !defined(CAPI_FORCE_POLL)
#include <sys/epoll.h>
#define CP_EPOLL 1
#elif (defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)) && !defined(CAPI_FORCE_POLL) && UINTPTR_MAX >= UINT64_MAX
#include <sys/event.h>
#define CP_KQUEUE 1
#else
#define CP_POLL 1
#endif

const char *capi_server_backend(void) {
#ifdef CP_EPOLL
    return "epoll";
#elif defined(CP_KQUEUE)
    return "kqueue";
#else
    return "poll";
#endif
}

bool cp_reactor_uses_poll(void) {
#ifdef CP_POLL
    return true;
#else
    return false;
#endif
}

int cp_reactor_open(cp_reactor *r, size_t max_connections) {
    *r = (cp_reactor){.fd = -1};
#ifdef CP_EPOLL
    (void)max_connections;
    r->fd = epoll_create1(EPOLL_CLOEXEC);
    return r->fd < 0 ? -1 : 0;
#elif defined(CP_KQUEUE)
    (void)max_connections;
    r->fd = kqueue();
    if (r->fd < 0) return -1;
    if (fcntl(r->fd, F_SETFD, FD_CLOEXEC) < 0) { close(r->fd); r->fd = -1; return -1; }
    return 0;
#else
    r->pollcap = max_connections + 2;
    r->pollfds = calloc(r->pollcap, sizeof(*r->pollfds));
    r->pollkeys = calloc(r->pollcap, sizeof(*r->pollkeys));
    if (!r->pollfds || !r->pollkeys) {
        free(r->pollfds); free(r->pollkeys);
        r->pollfds = NULL; r->pollkeys = NULL; r->pollcap = 0;
        return -1;
    }
    return 0;
#endif
}

void cp_reactor_close(cp_reactor *r) {
    if (!r) return;
    if (r->fd >= 0) { close(r->fd); r->fd = -1; }
    free(r->pollfds); r->pollfds = NULL;
    free(r->pollkeys); r->pollkeys = NULL;
    r->pollcap = 0;
}

int cp_reactor_watch_readonly(cp_reactor *r, int fd, uint64_t key) {
#ifdef CP_EPOLL
    struct epoll_event event = {0};
    event.events = EPOLLIN;
    event.data.u64 = key;
    return epoll_ctl(r->fd, EPOLL_CTL_ADD, fd, &event);
#elif defined(CP_KQUEUE)
    struct kevent change;
    EV_SET(&change, (uintptr_t)fd, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, (void *)(uintptr_t)key);
    return kevent(r->fd, &change, 1, NULL, 0, NULL);
#else
    (void)r; (void)fd; (void)key;
    return 0;
#endif
}

void cp_reactor_unwatch_readonly(cp_reactor *r, int fd) {
#ifdef CP_EPOLL
    (void)epoll_ctl(r->fd, EPOLL_CTL_DEL, fd, NULL);
#elif defined(CP_KQUEUE)
    struct kevent change;
    EV_SET(&change, (uintptr_t)fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    (void)kevent(r->fd, &change, 1, NULL, 0, NULL);
#else
    (void)r; (void)fd;
#endif
}

int cp_reactor_watch(cp_reactor *r, int fd, uint64_t key, bool writing, bool add) {
#ifdef CP_EPOLL
    struct epoll_event event = {0};
    event.events = (uint32_t)(writing ? EPOLLOUT : EPOLLIN);
    event.data.u64 = key;
    return epoll_ctl(r->fd, add ? EPOLL_CTL_ADD : EPOLL_CTL_MOD, fd, &event);
#elif defined(CP_KQUEUE)
    struct kevent changes[2];
    (void)add;
    EV_SET(&changes[0], (uintptr_t)fd, EVFILT_READ, EV_ADD | (writing ? EV_DISABLE : EV_ENABLE), 0, 0, (void *)(uintptr_t)key);
    EV_SET(&changes[1], (uintptr_t)fd, EVFILT_WRITE, EV_ADD | (writing ? EV_ENABLE : EV_DISABLE), 0, 0, (void *)(uintptr_t)key);
    return kevent(r->fd, changes, 2, NULL, 0, NULL);
#else
    (void)r; (void)fd; (void)key; (void)writing; (void)add;
    return 0;
#endif
}

void cp_reactor_unwatch(cp_reactor *r, int fd) {
#ifdef CP_EPOLL
    (void)epoll_ctl(r->fd, EPOLL_CTL_DEL, fd, NULL);
#elif defined(CP_KQUEUE)
    struct kevent changes[2];
    EV_SET(&changes[0], (uintptr_t)fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    EV_SET(&changes[1], (uintptr_t)fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
    (void)kevent(r->fd, changes, 2, NULL, 0, NULL);
#else
    (void)r; (void)fd;
#endif
}

int cp_reactor_wait(cp_reactor *r, cp_event *events, int max_events, int timeout_ms,
                    const cp_poll_entry *entries, size_t nentries) {
#ifdef CP_EPOLL
    (void)entries; (void)nentries;
    struct epoll_event ready[128];
    int cap = max_events < 128 ? max_events : 128;
    int count = epoll_wait(r->fd, ready, cap, timeout_ms);
    for (int i = 0; i < count; ++i) {
        events[i] = (cp_event){ready[i].data.u64,
            (ready[i].events & (EPOLLIN | EPOLLHUP)) != 0,
            (ready[i].events & (EPOLLOUT | EPOLLHUP)) != 0,
            (ready[i].events & EPOLLERR) != 0};
    }
    return count;
#elif defined(CP_KQUEUE)
    (void)entries; (void)nentries;
    struct kevent ready[128];
    int cap = max_events < 128 ? max_events : 128;
    struct timespec duration = {timeout_ms / 1000, (timeout_ms % 1000) * 1000000L};
    int count = kevent(r->fd, NULL, 0, ready, cap, &duration);
    for (int i = 0; i < count; ++i) {
        events[i] = (cp_event){(uint64_t)(uintptr_t)ready[i].udata,
            ready[i].filter == EVFILT_READ,
            ready[i].filter == EVFILT_WRITE,
            (ready[i].flags & EV_ERROR) != 0};
    }
    return count;
#else
    size_t n = nentries < r->pollcap ? nentries : r->pollcap;
    for (size_t i = 0; i < n; ++i) {
        r->pollfds[i] = (struct pollfd){entries[i].fd, (short)(entries[i].writing ? POLLOUT : POLLIN), 0};
        r->pollkeys[i] = entries[i].key;
    }
    int result = poll(r->pollfds, (nfds_t)n, timeout_ms);
    if (result <= 0) return result;
    int count = 0;
    for (size_t i = 0; i < n && count < max_events; ++i) {
        short re = r->pollfds[i].revents;
        if (!re) continue;
        events[count++] = (cp_event){r->pollkeys[i],
            (re & (POLLIN | POLLHUP)) != 0,
            (re & (POLLOUT | POLLHUP)) != 0,
            (re & (POLLERR | POLLNVAL)) != 0};
    }
    return count;
#endif
}
