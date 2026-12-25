/* A libusb-1.0 stand-in whose only device is the virtual Mac's USB port.

   The restore tools (libirecovery, usbmuxd, idevicerestore through them) are
   ordinary libusb programs; linked against this file instead of libusb they
   drive the guest exactly as they would drive a Mac on a cable, which is what
   Virtualization.framework does with its virtual USB device. On iOS there is
   no USB host at all, so this is also the only way they can run there.

   One device, present while the guest is on the bus. Each connection (the
   ROM's DFU mode, iBoot's recovery mode, the restore OS) is a new device with
   a new address, as on a real bus. Transfers run on one worker thread per
   endpoint (so each endpoint's data stays in order); completions are handed
   to callbacks from libusb_handle_events*, which a pipe in the poll set
   wakes. Hotplug callbacks report arrival and departure.

   The clients share a process here, and each expects its callbacks on the
   thread that runs its own event loop. So a context has its own completions,
   hotplug callbacks and pipe, and its own libusb_device for the connection. */

#include <errno.h>
#include <fcntl.h>
#include <libusb-1.0/libusb.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "usb_host.h"

static HvVirtioUsb *g_usb;
static int g_log;

void hv_libusb_shim_attach(HvVirtioUsb *d) {
    g_usb = d;
    g_log = getenv("HV_LIBUSB_LOG") != NULL;
}

/* ---- the device ---- */

/* A connection of the guest, which every context sees. */
typedef struct Conn {
    int refs;
    uint32_t session;
    uint8_t address;
    struct libusb_device_descriptor desc;
    uint8_t *configs[8];        /* raw configuration descriptors */
    uint16_t config_len[8];
    int gone;
} Conn;

/* One context's view of a connection. */
struct libusb_device {
    int refs;
    struct libusb_context *ctx;
    Conn *conn;
};

struct libusb_device_handle {
    struct libusb_device *dev;
    int config;
};

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static Conn *g_conn; /* the current connection, or NULL */
static uint8_t g_next_address = 1;
static uint8_t g_outstanding[32];   /* IN requests the guest still holds, per endpoint index */
static uint8_t *g_left[32];         /* the unread rest of the last IN response, per endpoint index */
static uint32_t g_left_off[32], g_left_len[32];

static int ep_index(uint8_t ep) { return (ep & 0x0f) | (ep & 0x80 ? 16 : 0); }

typedef struct Xfer {
    struct libusb_transfer *t;
    int cancel;
    struct Xfer *next;
} Xfer;

typedef struct Hotplug {
    int handle, events;
    libusb_hotplug_callback_fn cb;
    void *user;
    struct libusb_device *dev; /* what the callback was last told is there */
    struct Hotplug *next;
} Hotplug;

struct libusb_context {
    int refs;                       /* one until libusb_exit, one for each device (g_mu) */
    struct libusb_context *next;
    struct libusb_device *dev;      /* the current connection's, made when asked for (g_mu) */
    pthread_mutex_t cb_mu;          /* recursive: a callback may run the event loop (usbmuxd closes a device so) */
    int depth;                      /* event loops inside each other (cb_mu, as is hotplug) */
    Hotplug *hotplug;
    Xfer *done_head, *done_tail;    /* finished transfers (g_done_mu) */
    int pipe[2];                    /* wakes the event loop */
};
static struct libusb_context g_default; /* the context of callers that pass NULL */
static struct libusb_context *g_contexts;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void start(void);

static struct libusb_context *context_of(libusb_context *ctx) {
    pthread_once(&g_once, start);
    return ctx ? ctx : &g_default;
}

static void wake(struct libusb_context *c) {
    char b = 1;
    (void)!write(c->pipe[1], &b, 1);
}

static void conn_put_locked(Conn *n) {
    if (!n || --n->refs) return;
    for (int i = 0; i < 8; i++) free(n->configs[i]);
    free(n);
}

static void context_put_locked(struct libusb_context *c) {
    if (--c->refs) return; /* the default context keeps its own */
    if (c->pipe[0] >= 0) close(c->pipe[0]), close(c->pipe[1]);
    pthread_mutex_destroy(&c->cb_mu);
    free(c);
}

static void dev_put_locked(struct libusb_device *d) {
    if (!d || --d->refs) return;
    conn_put_locked(d->conn);
    context_put_locked(d->ctx);
    free(d);
}

static void dev_unref(struct libusb_device *d) {
    pthread_mutex_lock(&g_mu);
    dev_put_locked(d);
    pthread_mutex_unlock(&g_mu);
}

/* The context's device for the current connection, with a reference, or NULL. */
static struct libusb_device *current_dev(struct libusb_context *c) {
    pthread_mutex_lock(&g_mu);
    if (c->dev && c->dev->conn != g_conn) {
        struct libusb_device *old = c->dev;
        c->dev = NULL;
        dev_put_locked(old);
    }
    if (!c->dev && g_conn && (c->dev = calloc(1, sizeof *c->dev))) {
        *c->dev = (struct libusb_device){.refs = 1, .ctx = c, .conn = g_conn};
        c->refs++;
        g_conn->refs++;
    }
    struct libusb_device *d = c->dev;
    if (d) d->refs++;
    pthread_mutex_unlock(&g_mu);
    return d;
}

static int is_gone(const struct libusb_device *d) { return __atomic_load_n(&d->conn->gone, __ATOMIC_ACQUIRE); }

/* Read the descriptors of a fresh connection. */
static Conn *enumerate(uint32_t session) {
    if (hv_usb_reset(g_usb, 2000) != 0) return NULL;
    Conn *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->refs = 1;
    d->session = session;
    if (hv_usb_control(g_usb, 0x80, 6, 0x100, 0, &d->desc, 18, 2000) != 18) goto fail;
    for (int i = 0; i < d->desc.bNumConfigurations && i < 8; i++) {
        uint8_t head[9];
        if (hv_usb_control(g_usb, 0x80, 6, (uint16_t)(0x200 | i), 0, head, 9, 2000) < 4) goto fail;
        uint16_t total = (uint16_t)(head[2] | head[3] << 8);
        d->configs[i] = malloc(total);
        if (!d->configs[i] || hv_usb_control(g_usb, 0x80, 6, (uint16_t)(0x200 | i), 0, d->configs[i], total, 2000) != total)
            goto fail;
        d->config_len[i] = total;
    }
    d->address = g_next_address++;
    if (g_next_address > 127) g_next_address = 1;
    if (g_log)
        fprintf(stderr, "libusb shim: device %04x:%04x arrived (address %u, %u configurations)\n", d->desc.idVendor,
                d->desc.idProduct, d->address, d->desc.bNumConfigurations);
    return d;
fail:
    if (g_log) fprintf(stderr, "libusb shim: enumeration failed\n");
    conn_put_locked(d); /* nobody else has it yet */
    return NULL;
}

/* Tell the context's hotplug callbacks what changed since they were last told: each hears that its old device left,
   then that the new one arrived. Under cb_mu. A callback may add or remove callbacks, so look from the start again. */
static void deliver_hotplug(struct libusb_context *c) {
    for (;;) {
        struct libusb_device *now = current_dev(c);
        Hotplug *h = c->hotplug;
        while (h && h->dev == now) h = h->next;
        if (!h) {
            dev_unref(now);
            return;
        }
        int event = h->dev ? LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT : LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED;
        struct libusb_device *d = h->dev ? h->dev : libusb_ref_device(now);
        h->dev = h->dev ? NULL : now;
        if (event == LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT) dev_unref(now);
        if (h->events & event) h->cb(c, d, (libusb_hotplug_event)event, h->user);
        dev_unref(d);
    }
}

/* Make conn (or none) the current connection and have every event loop look. Under g_mu. */
static void set_conn_locked(Conn *conn) {
    g_conn = conn;
    for (struct libusb_context *c = g_contexts; c; c = c->next) wake(c);
}

/* Bring g_conn up to date with the guest: called from the device list and the
   event loop. */
static void refresh(void) {
    if (!g_usb) return;
    uint32_t session;
    pthread_mutex_lock(&g_mu);
    int on = hv_vusb_online(g_usb, &session); /* under g_mu, so it is no older than g_conn */
    Conn *old = g_conn;
    if (old && (!on || old->session != session)) {
        if (g_log) fprintf(stderr, "libusb shim: device left\n");
        __atomic_store_n(&old->gone, 1, __ATOMIC_RELEASE);
        set_conn_locked(NULL);
        conn_put_locked(old);
        memset(g_outstanding, 0, sizeof g_outstanding);
        for (int i = 0; i < 32; i++) free(g_left[i]), g_left[i] = NULL, g_left_len[i] = g_left_off[i] = 0;
    }
    int want = on && !g_conn;
    pthread_mutex_unlock(&g_mu);
    if (!want) return;
    static pthread_mutex_t enum_mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&enum_mu);
    pthread_mutex_lock(&g_mu);
    /* Another loop may have enumerated while this one waited, and the guest may have reconnected since. */
    int still = !g_conn && hv_vusb_online(g_usb, &session);
    pthread_mutex_unlock(&g_mu);
    Conn *conn = still ? enumerate(session) : NULL;
    if (conn) {
        uint32_t now;
        pthread_mutex_lock(&g_mu);
        if (hv_vusb_online(g_usb, &now) && now == session) set_conn_locked(conn);
        else conn_put_locked(conn); /* that connection is over: the next look finds the new one */
        pthread_mutex_unlock(&g_mu);
    }
    pthread_mutex_unlock(&enum_mu);
}

/* ---- transfers ---- */

typedef struct Worker {
    pthread_t th;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    Xfer *head, *tail;
    int ep;
} Worker;
static Worker g_workers[32];

static pthread_mutex_t g_done_mu = PTHREAD_MUTEX_INITIALIZER;

static Xfer *g_active[32]; /* the transfer each worker is running, for cancel */

static void sync_cb(struct libusb_transfer *t);

static void complete(Xfer *x, enum libusb_transfer_status st, int actual) {
    x->t->status = st;
    x->t->actual_length = actual;
    /* Synchronous calls may come from inside a callback (usbmuxd sets the
       configuration from one), so they must not wait for the event loop. */
    if (x->t->callback == sync_cb) {
        sync_cb(x->t);
        return;
    }
    /* Once the lock is dropped the callback may run and close everything, the context too. */
    pthread_mutex_lock(&g_done_mu);
    struct libusb_context *c = x->t->dev_handle->dev->ctx;
    x->next = NULL;
    if (c->done_tail) c->done_tail->next = x;
    else c->done_head = x;
    c->done_tail = x;
    wake(c);
    pthread_mutex_unlock(&g_done_mu);
}

/* Run one transfer synchronously, in slices so a cancel is noticed. */
static void run(Xfer *x) {
    struct libusb_transfer *t = x->t;
    int slice = 200, waited = 0, limit = t->timeout ? (int)t->timeout : 0;
    if (is_gone(t->dev_handle->dev)) {
        complete(x, LIBUSB_TRANSFER_NO_DEVICE, 0);
        return;
    }
    if (t->type == LIBUSB_TRANSFER_TYPE_CONTROL) {
        struct libusb_control_setup *s = (struct libusb_control_setup *)t->buffer;
        int r = hv_usb_control(g_usb, s->bmRequestType, s->bRequest, libusb_le16_to_cpu(s->wValue),
                               libusb_le16_to_cpu(s->wIndex), t->buffer + 8, libusb_le16_to_cpu(s->wLength),
                               limit ? limit : 60000);
        if (r >= 0) complete(x, LIBUSB_TRANSFER_COMPLETED, r); /* data bytes, not counting the setup */
        else complete(x, r == HV_USB_ESTALL ? LIBUSB_TRANSFER_STALL : r == HV_USB_ETIMEOUT ? LIBUSB_TRANSFER_TIMED_OUT
                                                                                            : LIBUSB_TRANSFER_NO_DEVICE, 0);
        return;
    }
    uint8_t ep = t->endpoint;
    int in = (ep & 0x80) != 0, ix = ep_index(ep);
    int acks = 1; /* responses that end this transfer */
    if (!in) {
        /* On a real bus the data goes in packets and fills the device's
           posted reads one after another; here each request is one read,
           which must fit the guest's buffer (16 KB, usbmux's receive size; a
           bigger one panics the guest's driver). So send it in pieces. */
        static int chunk;
        if (!chunk) chunk = getenv("HV_USB_OUT_CHUNK") ? atoi(getenv("HV_USB_OUT_CHUNK")) : 16384;
        acks = 0;
        if (t->length == 0) { /* a zero-length packet: this link delimits transfers itself */
            complete(x, LIBUSB_TRANSFER_COMPLETED, 0);
            return;
        }
        for (int off = 0; off < t->length || (off == 0 && t->length == 0); off += chunk) {
            int n = t->length - off < chunk ? t->length - off : chunk;
            if (hv_vusb_send(g_usb, HV_VUSB_REQ_DATA, ep, t->buffer + off, (uint32_t)n) != 0) {
                complete(x, LIBUSB_TRANSFER_NO_DEVICE, 0);
                return;
            }
            acks++;
            if (t->length == 0) break;
        }
    } else {
        /* The rest of a device write bigger than the last read: on a bus the
           host reads it in the next transfers, so serve it first. */
        pthread_mutex_lock(&g_mu);
        if (g_left_len[ix]) {
            int n = g_left_len[ix] < (uint32_t)t->length ? (int)g_left_len[ix] : t->length;
            memcpy(t->buffer, g_left[ix] + g_left_off[ix], (size_t)n);
            g_left_off[ix] += (uint32_t)n, g_left_len[ix] -= (uint32_t)n;
            if (!g_left_len[ix]) free(g_left[ix]), g_left[ix] = NULL, g_left_off[ix] = 0;
            pthread_mutex_unlock(&g_mu);
            complete(x, LIBUSB_TRANSFER_COMPLETED, n);
            return;
        }
        int have = g_outstanding[ix] > 0;
        if (!have) g_outstanding[ix]++;
        pthread_mutex_unlock(&g_mu);
        /* A request a cancelled transfer left with the guest is still good:
           its answer is the next data in the stream, so wait for that. */
        if (!have && hv_vusb_send_in(g_usb, ep, (uint32_t)t->length) != 0) {
            complete(x, LIBUSB_TRANSFER_NO_DEVICE, 0);
            return;
        }
    }
    for (;;) {
        HvVusbMsg m;
        int r = hv_vusb_recv(g_usb, ep, &m, slice);
        if (r < 0) {
            complete(x, LIBUSB_TRANSFER_NO_DEVICE, 0);
            return;
        }
        if (r > 0) {
            if (in) {
                pthread_mutex_lock(&g_mu);
                if (g_outstanding[ix]) g_outstanding[ix]--;
                pthread_mutex_unlock(&g_mu);
            }
            int n = 0;
            enum libusb_transfer_status st = LIBUSB_TRANSFER_COMPLETED;
            if (m.type == HV_VUSB_RSP_DATA) {
                n = in && m.len < (uint32_t)t->length ? (int)m.len : t->length;
                if (in && n) memcpy(t->buffer, m.data, (size_t)n);
                if (in && m.len > (uint32_t)t->length) { /* keep the rest for the next reads */
                    pthread_mutex_lock(&g_mu);
                    free(g_left[ix]);
                    g_left[ix] = m.data, m.data = NULL;
                    g_left_off[ix] = (uint32_t)n, g_left_len[ix] = m.len - (uint32_t)n;
                    pthread_mutex_unlock(&g_mu);
                }
            } else if (m.type == HV_VUSB_RSP_STALL) {
                st = LIBUSB_TRANSFER_STALL;
            } else {
                st = LIBUSB_TRANSFER_ERROR;
            }
            free(m.data);
            if (st == LIBUSB_TRANSFER_COMPLETED && --acks > 0) continue; /* more pieces to be taken */
            complete(x, st, n);
            return;
        }
        waited += slice;
        if (__atomic_load_n(&x->cancel, __ATOMIC_ACQUIRE)) {
            complete(x, LIBUSB_TRANSFER_CANCELLED, 0);
            return;
        }
        if (limit && waited >= limit) {
            complete(x, LIBUSB_TRANSFER_TIMED_OUT, 0);
            return;
        }
    }
}

static void *worker_main(void *arg) {
    Worker *w = arg;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        while (!w->head) pthread_cond_wait(&w->cv, &w->mu);
        Xfer *x = w->head;
        w->head = x->next;
        if (!w->head) w->tail = NULL;
        g_active[w->ep] = x;
        pthread_mutex_unlock(&w->mu);
        if (__atomic_load_n(&x->cancel, __ATOMIC_ACQUIRE)) complete(x, LIBUSB_TRANSFER_CANCELLED, 0);
        else run(x);
        pthread_mutex_lock(&w->mu);
        g_active[w->ep] = NULL;
        pthread_mutex_unlock(&w->mu);
    }
    return NULL;
}

static void context_init(struct libusb_context *c) {
    if (pipe(c->pipe) == 0) {
        fcntl(c->pipe[0], F_SETFL, O_NONBLOCK);
        fcntl(c->pipe[1], F_SETFL, O_NONBLOCK);
    } else
        c->pipe[0] = c->pipe[1] = -1; /* the event loop still looks every 100 ms */
    pthread_mutexattr_t ra;
    pthread_mutexattr_init(&ra);
    pthread_mutexattr_settype(&ra, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&c->cb_mu, &ra);
    pthread_mutexattr_destroy(&ra);
    pthread_mutex_lock(&g_mu);
    c->refs = 1;
    c->next = g_contexts;
    g_contexts = c;
    pthread_mutex_unlock(&g_mu);
}

static void start(void) {
    context_init(&g_default);
    for (int i = 0; i < 32; i++) {
        Worker *w = &g_workers[i];
        w->ep = i;
        pthread_mutex_init(&w->mu, NULL);
        pthread_cond_init(&w->cv, NULL);
        pthread_create(&w->th, NULL, worker_main, w);
    }
}

/* The private part of a transfer: libusb_alloc_transfer puts it in front. */
typedef struct {
    Xfer x;
    struct libusb_transfer t;
} XferBox;

struct libusb_transfer *libusb_alloc_transfer(int iso_packets) {
    (void)iso_packets;
    XferBox *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->x.t = &b->t;
    return &b->t;
}

static Xfer *xfer_of(struct libusb_transfer *t) {
    return &((XferBox *)((char *)t - offsetof(XferBox, t)))->x;
}

void libusb_free_transfer(struct libusb_transfer *t) {
    if (!t) return;
    if ((t->flags & LIBUSB_TRANSFER_FREE_BUFFER) && t->buffer) free(t->buffer);
    free((char *)t - offsetof(XferBox, t));
}

int libusb_submit_transfer(struct libusb_transfer *t) {
    if (!t->dev_handle || is_gone(t->dev_handle->dev)) return LIBUSB_ERROR_NO_DEVICE;
    Xfer *x = xfer_of(t);
    x->cancel = 0;
    x->next = NULL;
    int ix = t->type == LIBUSB_TRANSFER_TYPE_CONTROL ? 0 : ep_index(t->endpoint);
    Worker *w = &g_workers[ix];
    pthread_mutex_lock(&w->mu);
    if (w->tail) w->tail->next = x;
    else w->head = x;
    w->tail = x;
    pthread_cond_signal(&w->cv);
    pthread_mutex_unlock(&w->mu);
    return 0;
}

int libusb_cancel_transfer(struct libusb_transfer *t) {
    __atomic_store_n(&xfer_of(t)->cancel, 1, __ATOMIC_RELEASE);
    return 0;
}

static void drain_completions(struct libusb_context *c) {
    for (;;) {
        pthread_mutex_lock(&g_done_mu);
        Xfer *x = c->done_head;
        if (x) {
            c->done_head = x->next;
            if (!c->done_head) c->done_tail = NULL;
        }
        pthread_mutex_unlock(&g_done_mu);
        if (!x) break;
        struct libusb_transfer *t = x->t;
        int free_it = (t->flags & LIBUSB_TRANSFER_FREE_TRANSFER) != 0;
        if (t->callback) t->callback(t);
        if (free_it) libusb_free_transfer(t);
    }
}

/* Run the callbacks the context has waiting. An event loop inside a callback only takes completions: arrivals and
   departures wait for the outer one. */
static void deliver(struct libusb_context *c, int look) {
    pthread_mutex_lock(&c->cb_mu);
    char buf[64];
    while (read(c->pipe[0], buf, sizeof buf) > 0) { /* first, so that news from here on wakes the loop again */
    }
    if (c->depth++ == 0) {
        if (look) refresh();
        deliver_hotplug(c);
    }
    drain_completions(c);
    c->depth--;
    pthread_mutex_unlock(&c->cb_mu);
}

int libusb_handle_events_timeout_completed(libusb_context *ctx, struct timeval *tv, int *completed) {
    struct libusb_context *c = context_of(ctx);
    deliver(c, 1);
    if (completed && *completed) return 0;
    long us = tv ? tv->tv_sec * 1000000L + tv->tv_usec : 100000;
    if (us > 0) {
        struct pollfd p = {.fd = c->pipe[0], .events = POLLIN};
        poll(&p, 1, (int)((us + 999) / 1000));
        deliver(c, 0);
    }
    return 0;
}

int libusb_handle_events_timeout(libusb_context *ctx, struct timeval *tv) {
    return libusb_handle_events_timeout_completed(ctx, tv, NULL);
}

int libusb_handle_events_completed(libusb_context *ctx, int *completed) {
    struct timeval tv = {0, 100000};
    return libusb_handle_events_timeout_completed(ctx, &tv, completed);
}

int libusb_handle_events(libusb_context *ctx) { return libusb_handle_events_completed(ctx, NULL); }

const struct libusb_pollfd **libusb_get_pollfds(libusb_context *ctx) {
    struct {
        const struct libusb_pollfd *list[2];
        struct libusb_pollfd fd;
    } *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->fd.fd = context_of(ctx)->pipe[0];
    p->fd.events = POLLIN;
    p->list[0] = &p->fd;
    return (const struct libusb_pollfd **)p;
}

void libusb_free_pollfds(const struct libusb_pollfd **fds) { free((void *)fds); }

/* Arrivals are found by polling the guest, so the event loop must come back
   now and then even with nothing in flight. */
int libusb_get_next_timeout(libusb_context *ctx, struct timeval *tv) {
    (void)ctx;
    tv->tv_sec = 0;
    tv->tv_usec = 100000;
    return 1;
}

/* ---- synchronous API ---- */

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int done;
} SyncWait;

static void sync_cb(struct libusb_transfer *t) {
    SyncWait *s = t->user_data;
    pthread_mutex_lock(&s->mu);
    s->done = 1;
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->mu);
}

/* Callers of the sync API may not run an event loop (or may be inside one):
   the worker completes these directly. */
static int sync_xfer(struct libusb_transfer *t) {
    SyncWait s = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0};
    t->callback = sync_cb;
    t->user_data = &s;
    int r = libusb_submit_transfer(t);
    if (r) return r;
    pthread_mutex_lock(&s.mu);
    while (!s.done) pthread_cond_wait(&s.cv, &s.mu);
    pthread_mutex_unlock(&s.mu);
    switch (t->status) {
    case LIBUSB_TRANSFER_COMPLETED: return 0;
    case LIBUSB_TRANSFER_TIMED_OUT: return LIBUSB_ERROR_TIMEOUT;
    case LIBUSB_TRANSFER_STALL: return LIBUSB_ERROR_PIPE;
    case LIBUSB_TRANSFER_NO_DEVICE: return LIBUSB_ERROR_NO_DEVICE;
    case LIBUSB_TRANSFER_CANCELLED: return LIBUSB_ERROR_INTERRUPTED;
    default: return LIBUSB_ERROR_IO;
    }
}

int libusb_control_transfer(libusb_device_handle *h, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx,
                            unsigned char *data, uint16_t len, unsigned int timeout) {
    uint8_t *buf = malloc(8u + len);
    if (!buf) return LIBUSB_ERROR_NO_MEM;
    libusb_fill_control_setup(buf, rt, req, val, idx, len);
    if (!(rt & 0x80) && len) memcpy(buf + 8, data, len);
    struct libusb_transfer *t = libusb_alloc_transfer(0);
    libusb_fill_control_transfer(t, h, buf, NULL, NULL, timeout);
    int r = sync_xfer(t);
    int n = t->actual_length;
    if (!r && (rt & 0x80) && n) memcpy(data, buf + 8, (size_t)n);
    libusb_free_transfer(t);
    free(buf);
    return r ? r : n;
}

static int bulkish(libusb_device_handle *h, unsigned char ep, unsigned char *data, int len, int *done,
                   unsigned int timeout, unsigned char type) {
    struct libusb_transfer *t = libusb_alloc_transfer(0);
    libusb_fill_bulk_transfer(t, h, ep, data, len, NULL, NULL, timeout);
    t->type = type;
    int r = sync_xfer(t);
    if (done) *done = t->actual_length;
    libusb_free_transfer(t);
    return r;
}

int libusb_bulk_transfer(libusb_device_handle *h, unsigned char ep, unsigned char *data, int len, int *done,
                         unsigned int timeout) {
    return bulkish(h, ep, data, len, done, timeout, LIBUSB_TRANSFER_TYPE_BULK);
}

int libusb_interrupt_transfer(libusb_device_handle *h, unsigned char ep, unsigned char *data, int len, int *done,
                              unsigned int timeout) {
    return bulkish(h, ep, data, len, done, timeout, LIBUSB_TRANSFER_TYPE_INTERRUPT);
}

/* ---- context, devices, descriptors ---- */

int libusb_init(libusb_context **ctx) {
    context_of(NULL); /* the workers and the default context */
    if (!ctx) return 0;
    struct libusb_context *c = calloc(1, sizeof *c);
    if (!c) return LIBUSB_ERROR_NO_MEM;
    context_init(c);
    *ctx = c;
    return 0;
}

int libusb_init_context(libusb_context **ctx, const struct libusb_init_option *opts, int n) {
    (void)opts, (void)n;
    return libusb_init(ctx);
}

void libusb_exit(libusb_context *ctx) {
    struct libusb_context *c = context_of(ctx);
    pthread_mutex_lock(&c->cb_mu);
    while (c->hotplug) libusb_hotplug_deregister_callback(c, c->hotplug->handle);
    pthread_mutex_unlock(&c->cb_mu);
    pthread_mutex_lock(&g_mu);
    struct libusb_device *d = c->dev;
    c->dev = NULL;
    dev_put_locked(d);
    if (c != &g_default) { /* that one stays for the next libusb_init(NULL) */
        for (struct libusb_context **p = &g_contexts; *p; p = &(*p)->next)
            if (*p == c) {
                *p = c->next;
                break;
            }
        context_put_locked(c);
    }
    pthread_mutex_unlock(&g_mu);
}

void libusb_set_debug(libusb_context *ctx, int level) { (void)ctx, (void)level; }
int libusb_set_option(libusb_context *ctx, enum libusb_option o, ...) {
    (void)ctx, (void)o;
    return 0;
}

int libusb_has_capability(uint32_t cap) { return cap == LIBUSB_CAP_HAS_CAPABILITY || cap == LIBUSB_CAP_HAS_HOTPLUG; }

const struct libusb_version *libusb_get_version(void) {
    static const struct libusb_version v = {1, 0, 27, 0, "", "https://libusb.info (HengeVM stand-in)"};
    return &v;
}

const char *libusb_error_name(int code) {
    switch (code) {
    case 0: return "LIBUSB_SUCCESS";
    case LIBUSB_ERROR_IO: return "LIBUSB_ERROR_IO";
    case LIBUSB_ERROR_INVALID_PARAM: return "LIBUSB_ERROR_INVALID_PARAM";
    case LIBUSB_ERROR_ACCESS: return "LIBUSB_ERROR_ACCESS";
    case LIBUSB_ERROR_NO_DEVICE: return "LIBUSB_ERROR_NO_DEVICE";
    case LIBUSB_ERROR_NOT_FOUND: return "LIBUSB_ERROR_NOT_FOUND";
    case LIBUSB_ERROR_BUSY: return "LIBUSB_ERROR_BUSY";
    case LIBUSB_ERROR_TIMEOUT: return "LIBUSB_ERROR_TIMEOUT";
    case LIBUSB_ERROR_OVERFLOW: return "LIBUSB_ERROR_OVERFLOW";
    case LIBUSB_ERROR_PIPE: return "LIBUSB_ERROR_PIPE";
    case LIBUSB_ERROR_INTERRUPTED: return "LIBUSB_ERROR_INTERRUPTED";
    case LIBUSB_ERROR_NO_MEM: return "LIBUSB_ERROR_NO_MEM";
    case LIBUSB_ERROR_NOT_SUPPORTED: return "LIBUSB_ERROR_NOT_SUPPORTED";
    default: return "LIBUSB_ERROR_OTHER";
    }
}

ssize_t libusb_get_device_list(libusb_context *ctx, libusb_device ***list) {
    struct libusb_context *c = context_of(ctx);
    refresh();
    libusb_device **l = calloc(2, sizeof *l);
    if (!l) return LIBUSB_ERROR_NO_MEM;
    l[0] = current_dev(c);
    *list = l;
    return l[0] != NULL;
}

void libusb_free_device_list(libusb_device **list, int unref) {
    if (!list) return;
    if (unref)
        for (libusb_device **p = list; *p; p++) dev_unref(*p);
    free(list);
}

libusb_device *libusb_ref_device(libusb_device *d) {
    pthread_mutex_lock(&g_mu);
    d->refs++;
    pthread_mutex_unlock(&g_mu);
    return d;
}

void libusb_unref_device(libusb_device *d) { dev_unref(d); }

uint8_t libusb_get_bus_number(libusb_device *d) { (void)d; return 1; }
uint8_t libusb_get_device_address(libusb_device *d) { return d->conn->address; }
uint8_t libusb_get_port_number(libusb_device *d) { (void)d; return 1; }
int libusb_get_device_speed(libusb_device *d) { (void)d; return LIBUSB_SPEED_HIGH; }

int libusb_get_device_descriptor(libusb_device *d, struct libusb_device_descriptor *desc) {
    *desc = d->conn->desc;
    return 0;
}

int libusb_get_max_packet_size(libusb_device *d, unsigned char ep) {
    (void)d;
    return ep & 0x7f ? 512 : 64;
}

/* Parse one raw configuration descriptor into libusb's structures. */
static int parse_config(const uint8_t *raw, int len, struct libusb_config_descriptor **out) {
    if (len < 9) return LIBUSB_ERROR_IO;
    struct libusb_config_descriptor *c = calloc(1, sizeof *c);
    if (!c) return LIBUSB_ERROR_NO_MEM;
    c->bLength = raw[0];
    c->bDescriptorType = raw[1];
    c->wTotalLength = (uint16_t)(raw[2] | raw[3] << 8);
    c->bNumInterfaces = raw[4];
    c->bConfigurationValue = raw[5];
    c->iConfiguration = raw[6];
    c->bmAttributes = raw[7];
    c->MaxPower = raw[8];
    struct libusb_interface *ifs = calloc(c->bNumInterfaces ? c->bNumInterfaces : 1, sizeof *ifs);
    if (!ifs) {
        free(c);
        return LIBUSB_ERROR_NO_MEM;
    }
    c->interface = ifs;
    struct libusb_interface_descriptor *cur = NULL;
    for (int p = raw[0]; p + 2 <= len && raw[p] >= 2 && raw[p] <= len - p; p += raw[p]) {
        const uint8_t *q = raw + p;
        if (q[1] == LIBUSB_DT_INTERFACE && q[0] >= 9) {
            int n = q[2];
            if (n >= c->bNumInterfaces) continue;
            struct libusb_interface *i = &ifs[n];
            struct libusb_interface_descriptor *a = realloc((void *)i->altsetting, (i->num_altsetting + 1) * sizeof *a);
            if (!a) continue;
            i->altsetting = a;
            cur = &a[i->num_altsetting++];
            memset(cur, 0, sizeof *cur);
            cur->bLength = q[0];
            cur->bDescriptorType = q[1];
            cur->bInterfaceNumber = q[2];
            cur->bAlternateSetting = q[3];
            cur->bNumEndpoints = 0;
            cur->bInterfaceClass = q[5];
            cur->bInterfaceSubClass = q[6];
            cur->bInterfaceProtocol = q[7];
            cur->iInterface = q[8];
        } else if (q[1] == LIBUSB_DT_ENDPOINT && q[0] >= 7 && cur) {
            struct libusb_endpoint_descriptor *e = realloc((void *)cur->endpoint, (cur->bNumEndpoints + 1) * sizeof *e);
            if (!e) continue;
            cur->endpoint = e;
            struct libusb_endpoint_descriptor *x = &e[cur->bNumEndpoints++];
            memset(x, 0, sizeof *x);
            x->bLength = q[0];
            x->bDescriptorType = q[1];
            x->bEndpointAddress = q[2];
            x->bmAttributes = q[3];
            x->wMaxPacketSize = (uint16_t)(q[4] | q[5] << 8);
            x->bInterval = q[6];
        }
    }
    /* As libusb does, report the interfaces that are there, not the number promised: callers take the first
       setting of each without a check. */
    int found = 0;
    for (int i = 0; i < c->bNumInterfaces; i++)
        if (ifs[i].num_altsetting) ifs[found++] = ifs[i];
    c->bNumInterfaces = (uint8_t)found;
    *out = c;
    return 0;
}

int libusb_get_config_descriptor(libusb_device *d, uint8_t index, struct libusb_config_descriptor **c) {
    if (index >= 8 || !d->conn->configs[index]) return LIBUSB_ERROR_NOT_FOUND;
    return parse_config(d->conn->configs[index], d->conn->config_len[index], c);
}

int libusb_get_config_descriptor_by_value(libusb_device *d, uint8_t value, struct libusb_config_descriptor **c) {
    for (int i = 0; i < 8; i++)
        if (d->conn->configs[i] && d->conn->config_len[i] >= 6 && d->conn->configs[i][5] == value)
            return parse_config(d->conn->configs[i], d->conn->config_len[i], c);
    return LIBUSB_ERROR_NOT_FOUND;
}

int libusb_get_active_config_descriptor(libusb_device *d, struct libusb_config_descriptor **c) {
    return libusb_get_config_descriptor(d, 0, c);
}

void libusb_free_config_descriptor(struct libusb_config_descriptor *c) {
    if (!c) return;
    for (int i = 0; i < c->bNumInterfaces; i++) {
        const struct libusb_interface *f = &c->interface[i];
        for (int a = 0; a < f->num_altsetting; a++) free((void *)f->altsetting[a].endpoint);
        free((void *)f->altsetting);
    }
    free((void *)c->interface);
    free(c);
}

int libusb_open(libusb_device *d, libusb_device_handle **h) {
    if (is_gone(d)) return LIBUSB_ERROR_NO_DEVICE;
    libusb_device_handle *x = calloc(1, sizeof *x);
    if (!x) return LIBUSB_ERROR_NO_MEM;
    x->dev = libusb_ref_device(d);
    x->config = d->conn->configs[0] && d->conn->config_len[0] >= 6 ? d->conn->configs[0][5] : 1;
    *h = x;
    return 0;
}

void libusb_close(libusb_device_handle *h) {
    if (!h) return;
    dev_unref(h->dev);
    free(h);
}

libusb_device *libusb_get_device(libusb_device_handle *h) { return h->dev; }

int libusb_get_configuration(libusb_device_handle *h, int *config) {
    uint8_t v = 0;
    int r = libusb_control_transfer(h, 0x80, LIBUSB_REQUEST_GET_CONFIGURATION, 0, 0, &v, 1, 2000);
    if (r == 1) h->config = v;
    *config = h->config;
    return 0;
}

int libusb_set_configuration(libusb_device_handle *h, int config) {
    int r = libusb_control_transfer(h, 0x00, LIBUSB_REQUEST_SET_CONFIGURATION, (uint16_t)config, 0, NULL, 0, 2000);
    if (r < 0) return r;
    h->config = config;
    return 0;
}

int libusb_claim_interface(libusb_device_handle *h, int i) { (void)h, (void)i; return 0; }
int libusb_release_interface(libusb_device_handle *h, int i) { (void)h, (void)i; return 0; }
int libusb_kernel_driver_active(libusb_device_handle *h, int i) { (void)h, (void)i; return 0; }
int libusb_detach_kernel_driver(libusb_device_handle *h, int i) { (void)h, (void)i; return 0; }

int libusb_set_interface_alt_setting(libusb_device_handle *h, int i, int alt) {
    int r = libusb_control_transfer(h, 0x01, LIBUSB_REQUEST_SET_INTERFACE, (uint16_t)alt, (uint16_t)i, NULL, 0, 2000);
    return r < 0 ? r : 0;
}

int libusb_clear_halt(libusb_device_handle *h, unsigned char ep) {
    int r = libusb_control_transfer(h, 0x02, LIBUSB_REQUEST_CLEAR_FEATURE, 0, ep, NULL, 0, 2000);
    return r < 0 ? r : 0;
}

int libusb_reset_device(libusb_device_handle *h) {
    (void)h;
    return hv_usb_reset(g_usb, 2000) == 0 ? 0 : LIBUSB_ERROR_NOT_FOUND;
}

int libusb_get_string_descriptor_ascii(libusb_device_handle *h, uint8_t idx, unsigned char *data, int length) {
    uint8_t buf[256];
    if (!idx) return LIBUSB_ERROR_INVALID_PARAM;
    int r = libusb_control_transfer(h, 0x80, LIBUSB_REQUEST_GET_DESCRIPTOR, (uint16_t)(LIBUSB_DT_STRING << 8 | idx),
                                    0x409, buf, 255, 2000);
    if (r < 2) return r < 0 ? r : LIBUSB_ERROR_IO;
    int k = 0;
    for (int i = 2; i + 1 < r && k < length - 1; i += 2) data[k++] = buf[i + 1] ? '?' : buf[i];
    data[k] = 0;
    return k;
}

int libusb_hotplug_register_callback(libusb_context *ctx, int events, int flags, int vendor, int product,
                                     int dev_class, libusb_hotplug_callback_fn cb, void *user,
                                     libusb_hotplug_callback_handle *handle) {
    (void)vendor, (void)product, (void)dev_class;
    struct libusb_context *c = context_of(ctx);
    Hotplug *h = calloc(1, sizeof *h);
    if (!h) return LIBUSB_ERROR_NO_MEM;
    h->events = events;
    h->cb = cb;
    h->user = user;
    static int next_handle = 1;
    pthread_mutex_lock(&c->cb_mu);
    pthread_mutex_lock(&g_mu);
    h->handle = next_handle++;
    pthread_mutex_unlock(&g_mu);
    if (handle) *handle = h->handle;
    struct libusb_device *now = current_dev(c);
    h->dev = now; /* told of below, or not asked for */
    h->next = c->hotplug;
    c->hotplug = h;
    if ((flags & LIBUSB_HOTPLUG_ENUMERATE) && now && (events & LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED)) {
        libusb_ref_device(now);
        cb(c, now, LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED, user);
        dev_unref(now);
    }
    pthread_mutex_unlock(&c->cb_mu);
    return 0;
}

void libusb_hotplug_deregister_callback(libusb_context *ctx, libusb_hotplug_callback_handle handle) {
    struct libusb_context *c = context_of(ctx);
    pthread_mutex_lock(&c->cb_mu);
    for (Hotplug **p = &c->hotplug; *p; p = &(*p)->next)
        if ((*p)->handle == handle) {
            Hotplug *h = *p;
            *p = h->next;
            dev_unref(h->dev);
            free(h);
            break;
        }
    pthread_mutex_unlock(&c->cb_mu);
}
