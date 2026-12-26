/*
 * wayland-scroll-proxy.c
 *
 * Lightweight native Wayland wire-protocol proxy that scales ONLY touchpad
 * (WL_POINTER_AXIS_SOURCE_FINGER / CONTINUOUS) wl_pointer.axis deltas while
 * preserving native Wayland rendering, silky kinetic fling/inertia (axis_stop),
 * mouse wheel scrolling, pinch-to-zoom, DMA-BUF/SHM file descriptors, and
 * Flatpak sandbox compatibility.
 *
 * Build:
 *   gcc -O2 -Wall -Wextra -o ~/.local/bin/wayland-scroll-proxy wayland-scroll-proxy.c -lm
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define MAX_CLIENTS        128
#define MAX_TRACKED_IDS    64
#define MAX_FDS_PER_MSG    64
#define INIT_BUF_CAP       65536
#define MAX_PTR_FRAME_BUF  16384

/* Wayland wl_pointer axis_source enum */
#define WL_POINTER_AXIS_SOURCE_WHEEL       0
#define WL_POINTER_AXIS_SOURCE_FINGER      1
#define WL_POINTER_AXIS_SOURCE_CONTINUOUS  2
#define WL_POINTER_AXIS_SOURCE_WHEEL_TILT  3

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} ByteBuf;

typedef struct {
    int *fds;
    size_t len;
    size_t cap;
} FdQueue;

typedef struct {
    uint32_t id;
    uint32_t version;
} IdVer;

typedef struct {
    uint32_t id;
    uint32_t version;
    double remainder[2];
    int32_t frame_source;
    bool has_axis;
    uint8_t frame_buf[MAX_PTR_FRAME_BUF];
    size_t frame_len;
} PointerState;

typedef struct {
    bool active;
    int client_fd;
    int server_fd;

    /* Read-only sniffer buffer for client -> server protocol parsing */
    ByteBuf c2s_parse;
    /* Outbound queue client -> server */
    ByteBuf c2s_out;
    FdQueue c2s_out_fds;

    /* Inbound buffer server -> client */
    ByteBuf s2c_in;
    FdQueue s2c_in_fds;
    /* Outbound queue server -> client */
    ByteBuf s2c_out;
    FdQueue s2c_out_fds;

    /* Tracked Wayland object IDs */
    uint32_t registries[MAX_TRACKED_IDS];
    size_t n_registries;

    IdVer seats[MAX_TRACKED_IDS];
    size_t n_seats;

    PointerState pointers[MAX_TRACKED_IDS];
    size_t n_pointers;
} Client;

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_reload = 0;
static double g_scroll_factor = 0.15;
static char g_config_path[512] = "";
static bool g_debug = false;

static void on_sigterm(int sig) {
    (void)sig;
    g_stop = 1;
}

static void on_sighup(int sig) {
    (void)sig;
    g_reload = 1;
}

static void load_factor_from_config(void) {
    if (g_config_path[0] == '\0') return;
    FILE *f = fopen(g_config_path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == ';' || *p == '\0' || *p == '\n') continue;
        if (strncmp(p, "wayland_scroll_factor", 21) == 0) {
            char *eq = strchr(p, '=');
            if (eq) {
                char *end = NULL;
                double v = strtod(eq + 1, &end);
                if (end != eq + 1 && v >= 0.02 && v <= 5.0) {
                    g_scroll_factor = v;
                    fprintf(stderr, "[wayland-scroll-proxy] scroll_factor=%.4f\n", g_scroll_factor);
                }
            }
        }
    }
    fclose(f);
}

static bool bb_reserve(ByteBuf *b, size_t extra) {
    if (b->len + extra <= b->cap) return true;
    size_t new_cap = b->cap ? b->cap : INIT_BUF_CAP;
    while (new_cap < b->len + extra) {
        if (new_cap > (1u << 26)) return false; /* 64 MB safety cap */
        new_cap *= 2;
    }
    uint8_t *p = realloc(b->data, new_cap);
    if (!p) return false;
    b->data = p;
    b->cap = new_cap;
    return true;
}

static bool bb_append(ByteBuf *b, const void *src, size_t n) {
    if (n == 0) return true;
    if (!bb_reserve(b, n)) return false;
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return true;
}

static void bb_consume(ByteBuf *b, size_t n) {
    if (n == 0) return;
    if (n >= b->len) {
        b->len = 0;
        return;
    }
    memmove(b->data, b->data + n, b->len - n);
    b->len -= n;
}

static void bb_free(ByteBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

static bool fdq_push(FdQueue *q, const int *fds, size_t n) {
    if (n == 0) return true;
    if (q->len + n > q->cap) {
        size_t new_cap = q->cap ? q->cap : 64;
        while (new_cap < q->len + n) new_cap *= 2;
        int *p = realloc(q->fds, new_cap * sizeof(int));
        if (!p) return false;
        q->fds = p;
        q->cap = new_cap;
    }
    memcpy(q->fds + q->len, fds, n * sizeof(int));
    q->len += n;
    return true;
}

static void fdq_consume(FdQueue *q, size_t n) {
    if (n == 0) return;
    if (n > q->len) n = q->len;
    for (size_t i = 0; i < n; i++) close(q->fds[i]);
    if (n < q->len) {
        memmove(q->fds, q->fds + n, (q->len - n) * sizeof(int));
    }
    q->len -= n;
}

static void fdq_move_all(FdQueue *dst, FdQueue *src) {
    if (src->len == 0) return;
    if (fdq_push(dst, src->fds, src->len)) {
        src->len = 0;
    } else {
        fdq_consume(src, src->len);
    }
}

static void fdq_free(FdQueue *q) {
    for (size_t i = 0; i < q->len; i++) close(q->fds[i]);
    free(q->fds);
    q->fds = NULL;
    q->len = q->cap = 0;
}

static inline uint32_t rd_u32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline int32_t rd_i32(const uint8_t *p) {
    int32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline void wr_i32(uint8_t *p, int32_t v) {
    memcpy(p, &v, 4);
}

static bool has_registry(const Client *c, uint32_t id) {
    for (size_t i = 0; i < c->n_registries; i++) {
        if (c->registries[i] == id) return true;
    }
    return false;
}

static void add_registry(Client *c, uint32_t id) {
    if (has_registry(c, id)) return;
    if (c->n_registries < MAX_TRACKED_IDS) c->registries[c->n_registries++] = id;
}

static IdVer *find_seat(Client *c, uint32_t id) {
    for (size_t i = 0; i < c->n_seats; i++) {
        if (c->seats[i].id == id) return &c->seats[i];
    }
    return NULL;
}

static void add_seat(Client *c, uint32_t id, uint32_t version) {
    IdVer *s = find_seat(c, id);
    if (s) {
        s->version = version;
        return;
    }
    if (c->n_seats < MAX_TRACKED_IDS) {
        c->seats[c->n_seats].id = id;
        c->seats[c->n_seats].version = version;
        c->n_seats++;
    }
}

static PointerState *find_pointer(Client *c, uint32_t id) {
    for (size_t i = 0; i < c->n_pointers; i++) {
        if (c->pointers[i].id == id) return &c->pointers[i];
    }
    return NULL;
}

static void add_pointer(Client *c, uint32_t id, uint32_t version) {
    PointerState *p = find_pointer(c, id);
    if (p) {
        p->version = version;
        p->remainder[0] = p->remainder[1] = 0.0;
        p->frame_source = -1;
        p->has_axis = false;
        p->frame_len = 0;
        return;
    }
    if (c->n_pointers < MAX_TRACKED_IDS) {
        PointerState *np = &c->pointers[c->n_pointers++];
        memset(np, 0, sizeof(*np));
        np->id = id;
        np->version = version;
        np->frame_source = -1;
    }
}

static void remove_id(Client *c, uint32_t id) {
    for (size_t i = 0; i < c->n_registries; i++) {
        if (c->registries[i] == id) {
            c->registries[i] = c->registries[--c->n_registries];
            break;
        }
    }
    for (size_t i = 0; i < c->n_seats; i++) {
        if (c->seats[i].id == id) {
            c->seats[i] = c->seats[--c->n_seats];
            break;
        }
    }
    for (size_t i = 0; i < c->n_pointers; i++) {
        if (c->pointers[i].id == id) {
            c->pointers[i] = c->pointers[--c->n_pointers];
            break;
        }
    }
}

static void client_close(Client *c) {
    if (!c->active) return;
    if (c->client_fd >= 0) close(c->client_fd);
    if (c->server_fd >= 0) close(c->server_fd);
    bb_free(&c->c2s_parse);
    bb_free(&c->c2s_out);
    fdq_free(&c->c2s_out_fds);
    bb_free(&c->s2c_in);
    fdq_free(&c->s2c_in_fds);
    bb_free(&c->s2c_out);
    fdq_free(&c->s2c_out_fds);
    memset(c, 0, sizeof(*c));
    c->client_fd = c->server_fd = -1;
}

static bool set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static ssize_t recv_with_fds(int fd, uint8_t *buf, size_t buf_len, FdQueue *fdq) {
    struct iovec iov = { .iov_base = buf, .iov_len = buf_len };
    union {
        char buf[CMSG_SPACE(sizeof(int) * MAX_FDS_PER_MSG)];
        struct cmsghdr align;
    } cmsg_u;
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_u.buf;
    msg.msg_controllen = sizeof(cmsg_u.buf);

    ssize_t n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
    if (n <= 0) return n;

    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            size_t nfds = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            int *fds = (int *)CMSG_DATA(cm);
            if (!fdq_push(fdq, fds, nfds)) {
                for (size_t i = 0; i < nfds; i++) close(fds[i]);
            }
        }
    }
    return n;
}

static bool flush_out(int fd, ByteBuf *out, FdQueue *fdq) {
    while (out->len > 0) {
        struct iovec iov = { .iov_base = out->data, .iov_len = out->len };
        union {
            char buf[CMSG_SPACE(sizeof(int) * MAX_FDS_PER_MSG)];
            struct cmsghdr align;
        } cmsg_u;
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        size_t send_fds = fdq->len;
        if (send_fds > MAX_FDS_PER_MSG) send_fds = MAX_FDS_PER_MSG;
        if (send_fds > 0) {
            msg.msg_control = cmsg_u.buf;
            msg.msg_controllen = CMSG_SPACE(send_fds * sizeof(int));
            struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(send_fds * sizeof(int));
            memcpy(CMSG_DATA(cm), fdq->fds, send_fds * sizeof(int));
        }

        ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        bb_consume(out, (size_t)n);
        if (send_fds > 0) fdq_consume(fdq, send_fds);
    }
    return true;
}

static void sniff_client_messages(Client *c) {
    size_t off = 0;
    while (c->c2s_parse.len - off >= 8) {
        const uint8_t *m = c->c2s_parse.data + off;
        uint32_t obj = rd_u32(m);
        uint32_t word = rd_u32(m + 4);
        uint16_t op = (uint16_t)(word & 0xFFFFu);
        uint16_t sz = (uint16_t)(word >> 16);
        if (sz < 8 || (sz & 3u) != 0) {
            /* Desynced; stop sniffing to avoid corrupting anything */
            c->c2s_parse.len = 0;
            return;
        }
        if (c->c2s_parse.len - off < sz) break;

        if (obj == 1 && op == 1 && sz >= 12) {
            /* wl_display.get_registry(new_id registry) */
            uint32_t reg_id = rd_u32(m + 8);
            add_registry(c, reg_id);
        } else if (has_registry(c, obj) && op == 0 && sz >= 24) {
            /* wl_registry.bind(uint name, string interface, uint version, new_id id) */
            uint32_t str_len = rd_u32(m + 12);
            size_t padded = (str_len + 3u) & ~3u;
            if (str_len > 0 && 16u + padded + 8u <= sz) {
                const char *iface = (const char *)(m + 16);
                if (iface[str_len - 1] == '\0' && strcmp(iface, "wl_seat") == 0) {
                    uint32_t ver = rd_u32(m + 16 + padded);
                    uint32_t seat_id = rd_u32(m + 16 + padded + 4);
                    add_seat(c, seat_id, ver);
                    if (g_debug) {
                        fprintf(stderr, "[proxy] bound wl_seat id=%u ver=%u\n", seat_id, ver);
                    }
                }
            }
        } else {
            IdVer *seat = find_seat(c, obj);
            if (seat && op == 0 && sz >= 12) {
                /* wl_seat.get_pointer(new_id id) */
                uint32_t ptr_id = rd_u32(m + 8);
                add_pointer(c, ptr_id, seat->version);
                if (g_debug) {
                    fprintf(stderr, "[proxy] created wl_pointer id=%u ver=%u\n", ptr_id, seat->version);
                }
            } else if (op == 1 && find_pointer(c, obj) != NULL) {
                /* wl_pointer.release() */
                remove_id(c, obj);
            }
        }
        off += sz;
    }
    bb_consume(&c->c2s_parse, off);
}

static bool flush_pointer_frame(Client *c, PointerState *p, bool apply_scale) {
    if (p->frame_len == 0) return true;

    if (apply_scale && p->has_axis &&
        (p->frame_source == WL_POINTER_AXIS_SOURCE_FINGER ||
         p->frame_source == WL_POINTER_AXIS_SOURCE_CONTINUOUS)) {
        size_t off = 0;
        while (off + 8 <= p->frame_len) {
            uint8_t *m = p->frame_buf + off;
            uint32_t word = rd_u32(m + 4);
            uint16_t op = (uint16_t)(word & 0xFFFFu);
            uint16_t sz = (uint16_t)(word >> 16);
            if (sz < 8 || off + sz > p->frame_len) break;
            if (op == 4 && sz == 20) {
                /* wl_pointer.axis(uint time, uint axis, fixed value) */
                uint32_t axis = rd_u32(m + 12);
                int32_t raw_val = rd_i32(m + 16);
                size_t ai = (axis == 0) ? 0 : 1;
                double exact = (double)raw_val * g_scroll_factor + p->remainder[ai];
                int32_t scaled = (int32_t)llround(exact);
                p->remainder[ai] = exact - (double)scaled;
                wr_i32(m + 16, scaled);
                if (g_debug) {
                    fprintf(stderr, "[proxy] axis=%u raw=%d -> scaled=%d (factor=%.3f)\n",
                            axis, raw_val, scaled, g_scroll_factor);
                }
            }
            off += sz;
        }
    }

    bool ok = bb_append(&c->s2c_out, p->frame_buf, p->frame_len);
    p->frame_len = 0;
    p->has_axis = false;
    p->frame_source = -1;
    return ok;
}

static bool process_server_messages(Client *c) {
    /* Transfer any received FDs into outbound queue before emitting messages */
    if (c->s2c_in_fds.len > 0) {
        for (size_t i = 0; i < c->n_pointers; i++) {
            if (c->pointers[i].frame_len > 0) {
                if (!flush_pointer_frame(c, &c->pointers[i], false)) return false;
            }
        }
        fdq_move_all(&c->s2c_out_fds, &c->s2c_in_fds);
    }

    size_t off = 0;
    while (c->s2c_in.len - off >= 8) {
        const uint8_t *m = c->s2c_in.data + off;
        uint32_t obj = rd_u32(m);
        uint32_t word = rd_u32(m + 4);
        uint16_t op = (uint16_t)(word & 0xFFFFu);
        uint16_t sz = (uint16_t)(word >> 16);
        if (sz < 8 || (sz & 3u) != 0) {
            /* Forward remaining raw bytes if protocol ever desyncs */
            bool ok = bb_append(&c->s2c_out, c->s2c_in.data + off, c->s2c_in.len - off);
            c->s2c_in.len = 0;
            return ok;
        }
        if (c->s2c_in.len - off < sz) break;

        if (obj == 1 && op == 1 && sz >= 12) {
            /* wl_display.delete_id(uint id) */
            uint32_t dead_id = rd_u32(m + 8);
            PointerState *dp = find_pointer(c, dead_id);
            if (dp && dp->frame_len > 0) {
                if (!flush_pointer_frame(c, dp, false)) return false;
            }
            remove_id(c, dead_id);
            if (!bb_append(&c->s2c_out, m, sz)) return false;
            off += sz;
            continue;
        }

        if (has_registry(c, obj) && op == 0 && sz >= 20) {
            /* wl_registry.global(uint name, string interface, uint version) */
            uint32_t str_len = rd_u32(m + 12);
            size_t padded = (str_len + 3u) & ~3u;
            if (str_len > 0 && 16u + padded + 4u <= sz) {
                const char *iface = (const char *)(m + 16);
                if (iface[str_len - 1] == '\0' &&
                    strcmp(iface, "wp_security_context_manager_v1") == 0) {
                    /* Filter security-context so Flatpak mounts our proxy socket */
                    if (g_debug) {
                        fprintf(stderr, "[proxy] filtered wp_security_context_manager_v1\n");
                    }
                    off += sz;
                    continue;
                }
            }
            if (!bb_append(&c->s2c_out, m, sz)) return false;
            off += sz;
            continue;
        }

        PointerState *ptr = find_pointer(c, obj);
        if (ptr && ptr->version >= 5) {
            if (op == 4 && sz == 20) {
                /* axis */
                ptr->has_axis = true;
            } else if (op == 6 && sz == 12) {
                /* axis_source */
                ptr->frame_source = (int32_t)rd_u32(m + 8);
            } else if (op == 7 && sz == 16) {
                /* axis_stop: reset sub-pixel remainder for that axis */
                uint32_t axis = rd_u32(m + 12);
                ptr->remainder[(axis == 0) ? 0 : 1] = 0.0;
            } else if (op == 1) {
                /* leave: reset remainders */
                ptr->remainder[0] = ptr->remainder[1] = 0.0;
            }

            if (ptr->frame_len + sz > MAX_PTR_FRAME_BUF) {
                if (!flush_pointer_frame(c, ptr, false)) return false;
            }

            if (op == 5 && sz == 8) {
                /* frame: append and flush with scaling */
                memcpy(ptr->frame_buf + ptr->frame_len, m, sz);
                ptr->frame_len += sz;
                if (!flush_pointer_frame(c, ptr, true)) return false;
            } else if (ptr->frame_len > 0 || op == 4 || op == 6 || op == 7) {
                memcpy(ptr->frame_buf + ptr->frame_len, m, sz);
                ptr->frame_len += sz;
            } else {
                if (!bb_append(&c->s2c_out, m, sz)) return false;
            }
            off += sz;
            continue;
        }

        if (!bb_append(&c->s2c_out, m, sz)) return false;
        off += sz;
    }

    bb_consume(&c->s2c_in, off);
    return true;
}

static int connect_upstream(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    strcpy(addr.sun_path, path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    set_nonblock(fd);
    return fd;
}

int main(int argc, char **argv) {
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !rt[0]) {
        fprintf(stderr, "XDG_RUNTIME_DIR is not set\n");
        return 1;
    }
    const char *upstream_name = getenv("WAYLAND_DISPLAY");
    if (!upstream_name || !upstream_name[0]) upstream_name = "wayland-0";

    const char *listen_name = "wayland-chromium-scroll";
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(g_config_path, sizeof(g_config_path), "%s/.config/chromium-touchpad-autofix.conf", home);
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            listen_name = argv[++i];
        } else if (strcmp(argv[i], "--upstream") == 0 && i + 1 < argc) {
            upstream_name = argv[++i];
        } else if (strcmp(argv[i], "--factor") == 0 && i + 1 < argc) {
            g_scroll_factor = strtod(argv[++i], NULL);
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            snprintf(g_config_path, sizeof(g_config_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--debug") == 0) {
            g_debug = true;
        }
    }

    load_factor_from_config();

    char upstream_path[256];
    char listen_path[256];
    if (upstream_name[0] == '/') {
        snprintf(upstream_path, sizeof(upstream_path), "%s", upstream_name);
    } else {
        snprintf(upstream_path, sizeof(upstream_path), "%s/%s", rt, upstream_name);
    }
    if (listen_name[0] == '/') {
        snprintf(listen_path, sizeof(listen_path), "%s", listen_name);
    } else {
        snprintf(listen_path, sizeof(listen_path), "%s/%s", rt, listen_name);
    }

    /* Avoid proxying to ourselves */
    if (strcmp(upstream_path, listen_path) == 0) {
        snprintf(upstream_path, sizeof(upstream_path), "%s/wayland-0", rt);
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_sigterm);
    signal(SIGINT, on_sigterm);
    signal(SIGHUP, on_sighup);

    unlink(listen_path);
    int srv_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv_fd < 0) {
        perror("socket");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(listen_path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "Listen path too long: %s\n", listen_path);
        close(srv_fd);
        return 1;
    }
    strcpy(addr.sun_path, listen_path);

    if (bind(srv_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(srv_fd);
        return 1;
    }
    chmod(listen_path, 0600);

    if (listen(srv_fd, 32) < 0) {
        perror("listen");
        unlink(listen_path);
        close(srv_fd);
        return 1;
    }
    set_nonblock(srv_fd);

    fprintf(stderr, "[wayland-scroll-proxy] listening=%s upstream=%s factor=%.4f\n",
            listen_path, upstream_path, g_scroll_factor);

    static Client clients[MAX_CLIENTS];
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i].client_fd = clients[i].server_fd = -1;
    }

    struct pollfd pfds[1 + MAX_CLIENTS * 2];
    int pfd_map[1 + MAX_CLIENTS * 2];
    int pfd_role[1 + MAX_CLIENTS * 2]; /* 0 = client, 1 = server */
    uint8_t tmp_buf[65536];

    while (!g_stop) {
        if (g_reload) {
            g_reload = 0;
            load_factor_from_config();
        }

        nfds_t nfds = 0;
        pfds[nfds].fd = srv_fd;
        pfds[nfds].events = POLLIN;
        pfd_map[nfds] = -1;
        pfd_role[nfds] = -1;
        nfds++;

        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (!clients[i].active) continue;
            pfds[nfds].fd = clients[i].client_fd;
            pfds[nfds].events = POLLIN | (clients[i].s2c_out.len > 0 ? POLLOUT : 0);
            pfd_map[nfds] = i;
            pfd_role[nfds] = 0;
            nfds++;

            pfds[nfds].fd = clients[i].server_fd;
            pfds[nfds].events = POLLIN | (clients[i].c2s_out.len > 0 ? POLLOUT : 0);
            pfd_map[nfds] = i;
            pfd_role[nfds] = 1;
            nfds++;
        }

        int rc = poll(pfds, nfds, -1);
        if (rc < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }

        if (pfds[0].revents & POLLIN) {
            for (;;) {
                int cfd = accept4(srv_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (cfd < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    break;
                }
                int slot = -1;
                for (int i = 0; i < MAX_CLIENTS; i++) {
                    if (!clients[i].active) {
                        slot = i;
                        break;
                    }
                }
                if (slot < 0) {
                    close(cfd);
                    continue;
                }
                int ufd = connect_upstream(upstream_path);
                if (ufd < 0) {
                    close(cfd);
                    continue;
                }
                Client *c = &clients[slot];
                memset(c, 0, sizeof(*c));
                c->active = true;
                c->client_fd = cfd;
                c->server_fd = ufd;
                if (g_debug) {
                    fprintf(stderr, "[proxy] accepted client slot=%d\n", slot);
                }
            }
        }

        for (nfds_t k = 1; k < nfds; k++) {
            short ev = pfds[k].revents;
            if (!ev) continue;
            int idx = pfd_map[k];
            int role = pfd_role[k];
            Client *c = &clients[idx];
            if (!c->active) continue;

            if (ev & (POLLERR | POLLNVAL)) {
                client_close(c);
                continue;
            }

            if (role == 0) {
                /* Client socket */
                if (ev & POLLOUT) {
                    if (!flush_out(c->client_fd, &c->s2c_out, &c->s2c_out_fds)) {
                        client_close(c);
                        continue;
                    }
                }
                if (ev & (POLLIN | POLLHUP)) {
                    ssize_t n = recv_with_fds(c->client_fd, tmp_buf, sizeof(tmp_buf), &c->c2s_out_fds);
                    if (n <= 0) {
                        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                            continue;
                        }
                        client_close(c);
                        continue;
                    }
                    if (!bb_append(&c->c2s_out, tmp_buf, (size_t)n) ||
                        !bb_append(&c->c2s_parse, tmp_buf, (size_t)n)) {
                        client_close(c);
                        continue;
                    }
                    sniff_client_messages(c);
                    if (!flush_out(c->server_fd, &c->c2s_out, &c->c2s_out_fds)) {
                        client_close(c);
                        continue;
                    }
                }
            } else {
                /* Server socket */
                if (ev & POLLOUT) {
                    if (!flush_out(c->server_fd, &c->c2s_out, &c->c2s_out_fds)) {
                        client_close(c);
                        continue;
                    }
                }
                if (ev & (POLLIN | POLLHUP)) {
                    ssize_t n = recv_with_fds(c->server_fd, tmp_buf, sizeof(tmp_buf), &c->s2c_in_fds);
                    if (n <= 0) {
                        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                            continue;
                        }
                        client_close(c);
                        continue;
                    }
                    if (!bb_append(&c->s2c_in, tmp_buf, (size_t)n) ||
                        !process_server_messages(c)) {
                        client_close(c);
                        continue;
                    }
                    if (!flush_out(c->client_fd, &c->s2c_out, &c->s2c_out_fds)) {
                        client_close(c);
                        continue;
                    }
                }
            }
        }
    }

    for (int i = 0; i < MAX_CLIENTS; i++) client_close(&clients[i]);
    close(srv_fd);
    unlink(listen_path);
    return 0;
}
