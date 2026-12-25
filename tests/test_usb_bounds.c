/* The USB controller (devices/xhci.c), the USB device port (devices/virtio_usb.c, devices/bdif.c) and the libusb
   stand-in (host/libusb_shim.c): rings, lengths, addresses and descriptors that do not fit, and which event loop runs
   a client's callbacks. Guest memory and the guest's USB device are played here; nothing is translated or run. */
#include <libusb-1.0/libusb.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "bdif.h"
#include "usb_host.h"
#include "vmapple.h"
#include "xhci.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define RAM_SIZE (32ull << 20)
#define BAR VMAPPLE_PCIE_MMIO /* the controller's registers */
#define DOORBELL(n) (BAR + 0x2000 + 4u * (n))

static HvMachine m;
static HvPcie *bus;
static HvXhci *x;
static HvBdif *bdif;
static HvVirtioUsb *port;

static uint32_t rd32(uint64_t pa) {
    uint32_t v = 0;
    hv_phys_read(&m, pa, &v, 4);
    return v;
}
static void wr32(uint64_t pa, uint32_t v) { hv_phys_write(&m, pa, &v, 4); }
static void wr64(uint64_t pa, uint64_t v) { hv_phys_write(&m, pa, &v, 8); }
static uint8_t *ram(uint64_t pa) { return hv_phys_ptr(&m, pa, 1); }

/* ---- the USB controller ---- */

/* Where the driver keeps its structures. */
enum {
    DCBAA = VMAPPLE_MEM + 0x10000, ERST = VMAPPLE_MEM + 0x11000, INPUT = VMAPPLE_MEM + 0x12000,
    OUTPUT = VMAPPLE_MEM + 0x13000, EP0_RING = VMAPPLE_MEM + 0x14000, IN_RING = VMAPPLE_MEM + 0x15000,
    BUFFER = VMAPPLE_MEM + 0x16000, CMD_RING = VMAPPLE_MEM + 0x20000, EVENT_RING = VMAPPLE_MEM + 0x100000,
};
#define EVENTS 0x8000u /* more than any test makes, so the event ring never wraps */
#define EP_IN 3        /* the interrupt IN endpoint's index */
#define IOC (1u << 5)

enum { NORMAL = 1, SETUP = 2, DATA = 3, STATUS = 4, LINK = 6, NOOP = 8, ENABLE_SLOT = 9, ADDRESS_DEVICE = 11, CONFIGURE_EP = 12,
       DISABLE_SLOT = 10, RESET_EP = 14, STOP_EP = 15, SET_DEQUEUE = 16, NOOP_CMD = 23, TRANSFER_EVENT = 32, COMMAND_EVENT = 33 };

typedef struct { uint64_t ring; unsigned n; } Ring;
static Ring cmd, ep0, in_ep;
static unsigned seen; /* events read so far */

static uint64_t trb(Ring *r, uint64_t param, uint32_t status, uint32_t control) {
    uint64_t at = r->ring + 16ull * r->n++;
    uint32_t t[4] = {(uint32_t)param, (uint32_t)(param >> 32), status, control | 1};
    memcpy(ram(at), t, 16);
    return at;
}
static uint64_t command(int type, uint64_t param, int slot, int ep) {
    return trb(&cmd, param, 0, (uint32_t)type << 10 | (uint32_t)ep << 16 | (uint32_t)slot << 24);
}

typedef struct { uint64_t param; uint32_t status; int type, cc; } Event;
/* The next event the driver has not seen; type 0 if there is none. */
static Event next_event(void) {
    uint32_t t[4];
    memcpy(t, ram(EVENT_RING + 16ull * seen), 16);
    if (!(t[3] & 1)) return (Event){0};
    seen++;
    return (Event){(uint64_t)t[1] << 32 | t[0], t[2], (t[3] >> 10) & 0x3f, (int)(t[2] >> 24)};
}
static unsigned skip_events(void) {
    unsigned n = 0;
    while (next_event().type) n++;
    return n;
}

/* Reset the controller and give it empty rings, as a driver does at start. */
static void start_controller(void) {
    memset(ram(DCBAA), 0, 0x10000);
    memset(ram(CMD_RING), 0, EVENT_RING - CMD_RING);
    memset(ram(EVENT_RING), 0, EVENTS * 16);
    cmd = (Ring){CMD_RING, 0}, ep0 = (Ring){EP0_RING, 0}, in_ep = (Ring){IN_RING, 0};
    seen = 0;
    wr32(BAR + 0x40, 2); /* HCRST */
    uint64_t segment[2] = {EVENT_RING, EVENTS};
    memcpy(ram(ERST), segment, 16);
    wr32(BAR + 0x1000 + 0x28, 1);
    wr64(BAR + 0x1000 + 0x30, ERST);
    wr64(BAR + 0x40 + 0x30, DCBAA);
    wr64(BAR + 0x40 + 0x18, CMD_RING | 1);
    wr32(BAR + 0x40, 1); /* run */
    skip_events();
}

/* Slot 1: the device on a port (1 keyboard, 2 trackpad), addressed and with its interrupt endpoint configured. */
static void start_device(int on_port) {
    start_controller();
    wr64(DCBAA + 8, OUTPUT);
    uint32_t *in = (uint32_t *)ram(INPUT); /* control context, slot context, then the endpoints by index */
    in[1] = 1 | 2 | 1u << EP_IN;
    in[8 + 1] = (uint32_t)on_port << 16;
    in[8 * 2 + 2] = (uint32_t)EP0_RING | 1;
    in[8 * (EP_IN + 1) + 2] = (uint32_t)IN_RING | 1;
    command(ENABLE_SLOT, 0, 0, 0);
    command(ADDRESS_DEVICE, INPUT, 1, 0);
    command(CONFIGURE_EP, INPUT, 1, 0);
    wr32(DOORBELL(0), 0);
    for (int i = 0; i < 3; i++) {
        Event e = next_event();
        CHECK(e.type == COMMAND_EVENT && e.cc == 1);
    }
    CHECK(x->slots[1].dev == on_port - 1);
    wr32(DOORBELL(1), EP_IN);
}

static uint64_t setup(uint8_t type, uint8_t request, uint16_t value, uint16_t length) {
    return trb(&ep0, type | (uint64_t)request << 8 | (uint64_t)value << 16 | (uint64_t)length << 48, 8, (uint32_t)SETUP << 10 | 1u << 6);
}
static uint64_t data_in(uint64_t buffer, uint32_t length) {
    return trb(&ep0, buffer, length, (uint32_t)DATA << 10 | 1u << 16 | IOC);
}

static void test_capabilities(void) {
    CHECK((rd32(BAR) & 0xff) == 0x40);
    CHECK(rd32(BAR + 0x14) == 0x2000); /* DBOFF */
    for (uint32_t off = 0x1c; off < 0x40; off += 4) CHECK(rd32(BAR + off) == 0);
    uint64_t v = ~0ull;
    hv_phys_read(&m, BAR + 0x38, &v, 8);
    CHECK(v == 0);
}

static void test_reports(void) {
    /* A key arrives in the buffer the driver posted. */
    start_device(1);
    memset(ram(BUFFER), 0xee, 16);
    uint64_t at = trb(&in_ep, BUFFER, 8, (uint32_t)NORMAL << 10 | IOC);
    hv_xhci_key(x, 4, 1);
    hv_xhci_poll(x);
    Event e = next_event();
    CHECK(e.type == TRANSFER_EVENT && e.cc == 1 && e.param == at);
    CHECK(ram(BUFFER)[2] == 4 && ram(BUFFER)[8] == 0xee);
    /* A buffer of no bytes at the very start of RAM takes the report and nothing is written. */
    memset(ram(VMAPPLE_MEM), 0xee, 8);
    at = trb(&in_ep, VMAPPLE_MEM, 0, (uint32_t)NORMAL << 10 | IOC);
    hv_xhci_key(x, 4, 0);
    hv_xhci_poll(x);
    e = next_event();
    CHECK(e.type == TRANSFER_EVENT && e.cc == 1 && e.param == at);
    CHECK(ram(VMAPPLE_MEM)[0] == 0xee);
}

static void test_control_requests(void) {
    start_device(2);
    memset(ram(BUFFER), 0xee, 64);
    setup(0x80, 6, 0x100, 18); /* the device descriptor */
    data_in(BUFFER, 18);
    trb(&ep0, 0, 0, (uint32_t)STATUS << 10 | IOC);
    setup(0xa1, 1, 0x013f, 16); /* input report 0x3f: sixteen zeros */
    data_in(BUFFER + 32, 16);
    trb(&ep0, 0, 0, (uint32_t)STATUS << 10 | IOC);
    wr32(DOORBELL(1), 1);
    CHECK(ram(BUFFER)[0] == 18 && ram(BUFFER)[8] == 0xac && ram(BUFFER)[18] == 0xee);
    int zeros = 1;
    for (int i = 0; i < 16; i++) zeros &= ram(BUFFER + 32)[i] == 0;
    CHECK(zeros);
    CHECK(ram(BUFFER + 32)[16] == 0xee);
    CHECK(skip_events() == 4);
}

/* DMA reaches RAM only: a transfer or a context placed on the controller's own doorbells rings none of them. */
static void test_dma_to_registers(void) {
    start_device(1);
    command(DISABLE_SLOT, 0, 1, 0); /* waits for a doorbell */
    memset(ram(BUFFER), 0xee, 32);
    setup(0x80, 0, 0, 2); /* GET_STATUS: two zeros */
    data_in(DOORBELL(0), 2);
    setup(0x80, 6, 0x100, 18);
    data_in(BUFFER, 18);
    wr32(DOORBELL(1), 1);
    CHECK(x->slots[1].dev == 0);
    CHECK(ram(BUFFER)[0] == 18);
    CHECK(next_event().type == TRANSFER_EVENT && next_event().type == TRANSFER_EVENT && next_event().type == 0);

    /* The trackpad's report starts with 2: as a doorbell value, an endpoint of the same slot. */
    start_device(2);
    uint64_t at = trb(&in_ep, DOORBELL(1), 4, (uint32_t)NORMAL << 10 | IOC);
    hv_xhci_touch_button(x, 1);
    hv_xhci_poll(x);
    CHECK(x->slots[1].ep_running[2] == 0);
    CHECK(next_event().param == at);
    hv_xhci_touch_button(x, 0);

    /* An output context whose endpoint 2 is doorbell 0: the commands still finish in order. */
    start_controller();
    wr64(DCBAA + 8, DOORBELL(0) - 32 * 2);
    uint64_t first = command(RESET_EP, 0, 1, 2), second = command(ENABLE_SLOT, 0, 0, 0);
    wr32(DOORBELL(0), 0);
    CHECK(next_event().param == first);
    CHECK(next_event().param == second);
}

static void test_endpoint_ids(void) {
    start_device(1);
    uint32_t before[8];
    memcpy(before, ram(OUTPUT), 32);
    static const int types[3] = {RESET_EP, STOP_EP, SET_DEQUEUE};
    for (int i = 0; i < 3; i++) command(types[i], 0, 1, 0);
    wr32(DOORBELL(0), 0);
    for (int i = 0; i < 3; i++) CHECK(next_event().cc == 5); /* TRB error */
    CHECK(!memcmp(before, ram(OUTPUT), 32)); /* the slot's own context */
    command(STOP_EP, 0, 1, EP_IN);
    wr32(DOORBELL(0), 0);
    CHECK(next_event().cc == 1);
    CHECK((rd32(OUTPUT + 32 * EP_IN) & 7) == 3 && !x->slots[1].ep_running[EP_IN]);
}

/* Rings without an end, or outside RAM: each doorbell comes back (or the test's alarm ends it). */
static void test_rings(void) {
    /* A dequeue pointer above RAM, with the cycle state an address without memory would match. */
    start_controller();
    wr64(BAR + 0x40 + 0x18, 1ull << 44);
    wr32(DOORBELL(0), 0);
    CHECK(skip_events() == 0);

    /* A command and a link back to it that does not toggle the cycle. */
    start_controller();
    command(NOOP_CMD, 0, 0, 0);
    trb(&cmd, CMD_RING, 0, (uint32_t)LINK << 10);
    wr32(DOORBELL(0), 0);
    CHECK(skip_events() > 0);
    /* The driver ends the loop: the next commands run. */
    cmd.n = 0;
    uint64_t at = command(ENABLE_SLOT, 0, 0, 0);
    memset(ram(CMD_RING + 16), 0, 16);
    hv_xhci_poll(x);
    CHECK(next_event().param == at);

    /* More commands at once than one go takes: polling gets them all. */
    start_controller();
    for (int i = 0; i < 10000; i++) command(NOOP_CMD, 0, 0, 0);
    wr32(DOORBELL(0), 0);
    for (int i = 0; i < 10; i++) hv_xhci_poll(x);
    CHECK(skip_events() == 10000);

    /* The same for the control endpoint. */
    start_device(1);
    trb(&ep0, 0, 0, (uint32_t)NOOP << 10);
    trb(&ep0, EP0_RING, 0, (uint32_t)LINK << 10);
    wr32(DOORBELL(1), 1);
    hv_xhci_poll(x);
    command(SET_DEQUEUE, 1ull << 44, 1, 1);
    wr32(DOORBELL(0), 0);
    wr32(DOORBELL(1), 1);
    CHECK(x->slots[1].ep[1].dequeue == 1ull << 44);

    /* And the interrupt endpoint, where such a TRB takes no report. */
    start_device(1);
    trb(&in_ep, 0, 0, (uint32_t)NOOP << 10);
    trb(&in_ep, IN_RING, 0, (uint32_t)LINK << 10);
    hv_xhci_key(x, 5, 1);
    hv_xhci_poll(x);
    CHECK(x->rhead != x->rtail);
    hv_xhci_key(x, 5, 0);
}

/* ---- the USB device port ---- */

#define VQ (VMAPPLE_MEM + 0x200000)        /* the response queue: descriptors, available ring, used ring */
#define PAYLOAD (VMAPPLE_MEM + 0x400000)   /* one 4 MB buffer */
#define NOWHERE 0x0000100000000000ull      /* no memory and no device */
#define MAX_RESPONSE (4u << 20)            /* HV_VUSB_MAX_RESPONSE */
#define MAX_WAITING (64ull << 20)          /* HV_VUSB_MAX_WAITING */

typedef struct { uint64_t addr; uint32_t len; uint16_t flags, next; } Desc;

static uint64_t waiting_bytes(void) {
    uint64_t n = 0;
    for (uint32_t i = port->in_head; i != port->in_tail; i++) n += port->in[i % HV_VUSB_RING].len;
    return n;
}

static void start_queue(void) {
    memset(ram(VQ), 0, 0x3000);
    HvVirtq *q = &port->vio.q[1];
    memset(q, 0, sizeof *q);
    q->size = 64, q->enabled = 1;
    q->desc = VQ, q->avail = VQ + 0x1000, q->used = VQ + 0x2000;
    port->vio.status = 0;
    hv_virtio_usb_poll(port);
    port->vio.status = 4; /* DRIVER_OK */
    hv_virtio_usb_poll(port);
}

/* Offer a response in n readable buffers. */
static void offer(const HvVirtqSeg *seg, int n) {
    Desc *d = (Desc *)ram(VQ);
    for (int i = 0; i < n; i++) d[i] = (Desc){seg[i].addr, seg[i].len, i + 1 < n, (uint16_t)(i + 1)};
    uint16_t *avail = (uint16_t *)ram(VQ + 0x1000);
    avail[2 + avail[1] % 64] = 0;
    avail[1]++;
    hv_virtio_usb_poll(port);
}

static void test_virtio_responses(void) {
    start_queue();
    uint8_t *p = ram(PAYLOAD);
    for (uint32_t i = 0; i < 65536; i++) p[i] = (uint8_t)(i * 7);
    p[0] = HV_VUSB_RSP_DATA, p[1] = 0x81;
    /* 64 KB in four pieces arrives whole. */
    HvVirtqSeg s[32];
    for (int i = 0; i < 4; i++) s[i] = (HvVirtqSeg){PAYLOAD + 16384u * i, 16384, 0};
    offer(s, 4);
    HvVusbMsg r = {0};
    CHECK(hv_vusb_recv(port, 0x81, &r, 0) == 1);
    CHECK(r.type == HV_VUSB_RSP_DATA && r.len == 65534 && r.data && !memcmp(r.data, p + 2, 65534));
    free(r.data);

    /* Its second buffer is not in memory: only what was copied counts. */
    s[0] = (HvVirtqSeg){PAYLOAD, 8, 0};
    s[1] = (HvVirtqSeg){NOWHERE, 0x80000000u, 0};
    offer(s, 2);
    CHECK(waiting_bytes() <= MAX_RESPONSE);
    hv_vusb_flush(port);
    s[1].len = 64;
    offer(s, 2);
    memset(&r, 0, sizeof r);
    CHECK(hv_vusb_recv(port, 0x81, &r, 0) == 1 && r.len == 6);
    free(r.data);

    /* The same 4 MB over and over: refused, the host's read ends, and the driver gets its buffer back. */
    for (int i = 0; i < 32; i++) s[i] = (HvVirtqSeg){PAYLOAD, 4u << 20, 0};
    uint16_t used = ((uint16_t *)ram(VQ + 0x2000))[1];
    offer(s, 32);
    CHECK((uint16_t)(((uint16_t *)ram(VQ + 0x2000))[1] - used) == 1);
    memset(&r, 0, sizeof r);
    CHECK(hv_vusb_recv(port, 0x81, &r, 0) == 1);
    CHECK(r.type == HV_VUSB_RSP_ABORT && r.len == 0);
    free(r.data);

    /* Responses nobody reads stop at the total, and reading makes room again. */
    s[0] = (HvVirtqSeg){PAYLOAD, 4u << 20, 0};
    for (int i = 0; i < 20; i++) offer(s, 1);
    uint64_t full = waiting_bytes();
    CHECK(full <= MAX_WAITING && full > MAX_WAITING / 2);
    memset(&r, 0, sizeof r);
    CHECK(hv_vusb_recv(port, 0x81, &r, 0) == 1);
    free(r.data);
    offer(s, 1);
    CHECK(waiting_bytes() == full);
    hv_vusb_flush(port);
    CHECK(waiting_bytes() == 0);
    offer(s, 1);
    CHECK(waiting_bytes() == (4u << 20) - 2);
    port->vio.status = 0;
    hv_virtio_usb_poll(port);
}

static void test_rom_responses(void) {
    uint64_t channel = VMAPPLE_BDOOR + 0x100000, chain = VMAPPLE_MEM + 0x210000;
    wr32(channel + 0x400, 1);
    wr32(channel + 0x410, 1);
    struct { uint64_t addr; uint32_t len; uint16_t one, flags; } d[5];
    ram(PAYLOAD)[0] = HV_VUSB_RSP_DATA, ram(PAYLOAD)[1] = 0x81;
    d[0].addr = PAYLOAD, d[0].len = 4096, d[0].one = 1, d[0].flags = 0;
    memcpy(ram(chain), d, 16);
    wr64(channel + 0x408, chain);
    HvVusbMsg r = {0};
    CHECK(hv_vusb_recv(port, 0x81, &r, 0) == 1 && r.type == HV_VUSB_RSP_DATA && r.len == 4094);
    free(r.data);
    for (int i = 0; i < 5; i++) d[i] = d[0], d[i].len = 4u << 20, d[i].flags = i < 4;
    memcpy(ram(chain), d, sizeof d);
    wr64(channel + 0x408, chain);
    CHECK(rd32(channel + 0x10) == 1); /* done */
    memset(&r, 0, sizeof r);
    CHECK(hv_vusb_recv(port, 0x81, &r, 0) == 1);
    CHECK(r.type == HV_VUSB_RSP_ABORT && r.len == 0);
    free(r.data);
    wr32(channel + 0x400, 0);
}

/* ---- the libusb stand-in ---- */

/* The guest's USB device: answers control requests from these descriptors, and every IN request at once. */
static uint8_t config[256];
static uint16_t config_len;
static atomic_int stop_guest;
static atomic_int reconnect_on_reset; /* the next bus reset meets a guest that starts a new connection */
static atomic_int lookers;            /* how many new threads have asked which connection there is */

/* The stand-in's hv_vusb_online here: the Makefile gives it this name. */
int counted_online(HvVirtioUsb *d, uint32_t *session);
int counted_online(HvVirtioUsb *d, uint32_t *session) {
    int on = hv_vusb_online(d, session);
    static _Thread_local int looked;
    if (!looked++) atomic_fetch_add(&lookers, 1);
    return on;
}

static void *guest(void *arg) {
    (void)arg;
    static const uint8_t device[18] = {18, 1, 0, 2, 0, 0, 0, 64, 0xac, 0x05, 0xa8, 0x12, 0, 1, 0, 0, 0, 1};
    while (!atomic_load(&stop_guest)) {
        HvVusbMsg q;
        if (!hv_vusb_take_request(port, &q)) {
            usleep(500);
            continue;
        }
        if (q.type == HV_VUSB_REQ_RESET && atomic_exchange(&reconnect_on_reset, 0)) {
            /* Go on once the other event loop has seen this connection too: it then waits for this enumeration. */
            for (int i = 0; i < 10000 && atomic_load(&lookers) < 2; i++) usleep(500);
            CHECK(atomic_load(&lookers) == 2);
            hv_vusb_set_online(port, 1);
        } else if (q.type == HV_VUSB_REQ_RESET) {
            hv_vusb_put_response(port, HV_VUSB_RSP_RESET, 0, NULL, 0);
        } else if (q.ep & 0x80) {
            hv_vusb_put_response(port, HV_VUSB_RSP_DATA, q.ep, "hello", 5);
        } else if (q.ep == 0 && q.data && q.len >= 8 && q.data[0] == 0x80 && q.data[1] == 6) {
            uint32_t want = (uint32_t)(q.data[6] | q.data[7] << 8);
            const uint8_t *d = q.data[3] == 1 ? device : config;
            uint32_t n = q.data[3] == 1 ? 18 : config_len;
            hv_vusb_put_response(port, HV_VUSB_RSP_DATA, 0, d, n < want ? n : want);
        } else {
            hv_vusb_put_response(port, HV_VUSB_RSP_DATA, q.ep, NULL, 0);
        }
        free(q.data);
    }
    return NULL;
}

/* Reconnect with a configuration, and read it back the way usbmuxd does. */
static struct libusb_config_descriptor *read_config(libusb_context *ctx, const uint8_t *raw, uint16_t len) {
    hv_vusb_set_online(port, 0);
    memcpy(config, raw, len);
    config_len = len;
    hv_vusb_set_online(port, 1);
    libusb_device **list = NULL;
    struct libusb_config_descriptor *c = NULL;
    CHECK(libusb_get_device_list(ctx, &list) == 1);
    if (list && list[0]) CHECK(libusb_get_config_descriptor(list[0], 0, &c) == 0);
    libusb_free_device_list(list, 1);
    return c;
}

#define CONFIG(total, interfaces) 9, 2, (total), 0, (interfaces), 1, 0, 0x80, 50
#define INTERFACE(n, endpoints) 9, 4, (n), 0, (endpoints), 0xff, 0xfe, 2, 0
#define ENDPOINT(address) 7, 5, (address), 2, 0, 2, 0

static void test_config_descriptors(libusb_context *ctx) {
    static const uint8_t whole[] = {CONFIG(41, 2), INTERFACE(0, 2), ENDPOINT(0x04), ENDPOINT(0x85), INTERFACE(1, 0)};
    struct libusb_config_descriptor *c = read_config(ctx, whole, sizeof whole);
    CHECK(c && c->bNumInterfaces == 2 && c->interface[0].num_altsetting == 1 && c->interface[1].num_altsetting == 1);
    CHECK(c && c->interface[0].altsetting[0].bNumEndpoints == 2 &&
          c->interface[0].altsetting[0].endpoint[1].bEndpointAddress == 0x85);
    libusb_free_config_descriptor(c);

    /* Fewer interfaces than promised, none at all, and only the second: each one listed has a setting. */
    static const uint8_t none[] = {CONFIG(9, 1)};
    static const uint8_t second[] = {CONFIG(18, 2), INTERFACE(1, 0)};
    c = read_config(ctx, none, sizeof none);
    for (int i = 0; c && i < c->bNumInterfaces; i++) CHECK(c->interface[i].altsetting != NULL);
    libusb_free_config_descriptor(c);
    c = read_config(ctx, second, sizeof second);
    CHECK(c && c->interface[0].altsetting && c->interface[0].altsetting[0].bInterfaceNumber == 1);
    for (int i = 0; c && i < c->bNumInterfaces; i++) CHECK(c->interface[i].altsetting != NULL);
    libusb_free_config_descriptor(c);

    /* The last descriptor's length runs past the end: it is not read. */
    static const uint8_t cut[] = {CONFIG(20, 255), INTERFACE(0, 0), 9, 4};
    static const uint8_t cut_endpoint[] = {CONFIG(20, 1), INTERFACE(0, 1), 7, 5};
    c = read_config(ctx, cut, sizeof cut);
    int settings = 0;
    for (int i = 0; c && i < c->bNumInterfaces; i++) settings += c->interface[i].num_altsetting;
    CHECK(settings == 1);
    libusb_free_config_descriptor(c);
    c = read_config(ctx, cut_endpoint, sizeof cut_endpoint);
    CHECK(c && c->interface[0].altsetting[0].bNumEndpoints == 0);
    libusb_free_config_descriptor(c);
}

static int transfers_done;
static libusb_context *run_inside; /* the event loop a callback runs, as usbmuxd's do when a device closes */

static void on_transfer(struct libusb_transfer *t) {
    CHECK(t->status == LIBUSB_TRANSFER_COMPLETED && t->actual_length == 5 && !memcmp(t->buffer, "hello", 5));
    transfers_done++;
    struct timeval none = {0, 0};
    libusb_handle_events_timeout(run_inside, &none);
}

typedef struct { int arrived, left; } Seen;
static int on_hotplug(libusb_context *ctx, libusb_device *d, libusb_hotplug_event event, void *user) {
    (void)ctx, (void)d;
    Seen *s = user;
    if (event == LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED) s->arrived++;
    else s->left++;
    return 0;
}

static void run_loop(libusb_context *ctx, int times) {
    for (int i = 0; i < times; i++) {
        struct timeval tv = {0, 20000};
        libusb_handle_events_timeout(ctx, &tv);
    }
}

/* a and b are two clients in one process; everything here runs on one thread, so a callback that arrives while b's
   event loop runs is one that would run on b's thread. */
static void test_contexts(libusb_context *a, libusb_context *b) {
    hv_vusb_set_online(port, 0);
    run_loop(a, 1);
    run_loop(b, 1);
    Seen seen_a = {0, 0}, seen_b = {0, 0};
    libusb_hotplug_callback_handle ha, hb;
    int events = LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED | LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT, any = LIBUSB_HOTPLUG_MATCH_ANY;
    CHECK(libusb_hotplug_register_callback(a, events, LIBUSB_HOTPLUG_ENUMERATE, any, any, any, on_hotplug, &seen_a, &ha) == 0);
    CHECK(libusb_hotplug_register_callback(b, events, LIBUSB_HOTPLUG_ENUMERATE, any, any, any, on_hotplug, &seen_b, &hb) == 0);
    hv_vusb_set_online(port, 1);
    libusb_device **list = NULL;
    CHECK(libusb_get_device_list(b, &list) == 1);
    CHECK(seen_a.arrived == 0 && seen_b.arrived == 0); /* only an event loop runs callbacks */
    libusb_free_device_list(list, 1);
    run_loop(b, 2);
    CHECK(seen_a.arrived == 0 && seen_b.arrived == 1);
    run_loop(a, 2);
    CHECK(seen_a.arrived == 1 && seen_b.arrived == 1);

    libusb_device_handle *h = NULL;
    CHECK(libusb_get_device_list(a, &list) == 1);
    CHECK(list && list[0] && libusb_open(list[0], &h) == 0);
    libusb_free_device_list(list, 1);
    if (!h) return;
    static uint8_t buffer[64];
    int n = 0;
    CHECK(libusb_bulk_transfer(h, 0x81, buffer, sizeof buffer, &n, 5000) == 0 && n == 5);
    struct libusb_transfer *t = libusb_alloc_transfer(0);
    run_inside = a;
    transfers_done = 0;
    libusb_fill_bulk_transfer(t, h, 0x81, buffer, sizeof buffer, on_transfer, NULL, 0);
    CHECK(libusb_submit_transfer(t) == 0);
    /* a's descriptor says when the transfer is finished; b's loop leaves it alone. */
    const struct libusb_pollfd **fds = libusb_get_pollfds(a);
    struct pollfd p = {.fd = fds[0]->fd, .events = POLLIN};
    CHECK(poll(&p, 1, 5000) == 1);
    libusb_free_pollfds(fds);
    run_loop(b, 5);
    CHECK(transfers_done == 0);
    for (int i = 0; i < 100 && !transfers_done; i++) run_loop(a, 1);
    CHECK(transfers_done == 1);
    libusb_free_transfer(t);
    libusb_close(h);

    hv_vusb_set_online(port, 0);
    run_loop(b, 2);
    CHECK(seen_a.left == 0 && seen_b.left == 1);
    libusb_hotplug_deregister_callback(b, hb);
    run_loop(a, 2);
    CHECK(seen_a.left == 1 && seen_b.left == 1);
    CHECK(seen_a.arrived == 1 && seen_b.arrived == 1);
    libusb_hotplug_deregister_callback(a, ha);
}

static void *loop_thread(void *ctx) {
    run_loop(ctx, 2);
    return NULL;
}

/* The guest goes from one connection to the next without leaving the bus, while one client's event loop enumerates the
   first and the other's waits to: each client hears of one arrival, the new connection's, and of no departure. */
static void test_reconnect_while_enumerating(libusb_context *a, libusb_context *b) {
    hv_vusb_set_online(port, 0);
    run_loop(a, 1);
    run_loop(b, 1);
    Seen seen_a = {0, 0}, seen_b = {0, 0};
    libusb_hotplug_callback_handle ha, hb;
    int events = LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED | LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT, any = LIBUSB_HOTPLUG_MATCH_ANY;
    CHECK(libusb_hotplug_register_callback(a, events, LIBUSB_HOTPLUG_ENUMERATE, any, any, any, on_hotplug, &seen_a, &ha) == 0);
    CHECK(libusb_hotplug_register_callback(b, events, LIBUSB_HOTPLUG_ENUMERATE, any, any, any, on_hotplug, &seen_b, &hb) == 0);
    hv_vusb_set_online(port, 1);
    atomic_store(&lookers, 0);
    atomic_store(&reconnect_on_reset, 1);
    pthread_t ta, tb;
    int have_a = pthread_create(&ta, NULL, loop_thread, a) == 0, have_b = pthread_create(&tb, NULL, loop_thread, b) == 0;
    CHECK(have_a && have_b);
    if (have_a) pthread_join(ta, NULL);
    if (have_b) pthread_join(tb, NULL);
    run_loop(a, 3);
    run_loop(b, 3);
    CHECK(atomic_load(&reconnect_on_reset) == 0);
    CHECK(seen_a.arrived == 1 && seen_a.left == 0);
    CHECK(seen_b.arrived == 1 && seen_b.left == 0);
    hv_vusb_set_online(port, 0);
    run_loop(a, 2);
    run_loop(b, 2);
    CHECK(seen_a.arrived == 1 && seen_a.left == 1);
    CHECK(seen_b.arrived == 1 && seen_b.left == 1);
    libusb_hotplug_deregister_callback(a, ha);
    libusb_hotplug_deregister_callback(b, hb);
}

static void test_libusb(void) {
    hv_libusb_shim_attach(port);
    pthread_t th;
    if (pthread_create(&th, NULL, guest, NULL) != 0) {
        CHECK(!"the guest's thread starts");
        return;
    }
    libusb_context *a = NULL;
    CHECK(libusb_init(&a) == 0 && libusb_init(NULL) == 0);
    test_config_descriptors(a);
    test_contexts(a, NULL); /* usbmuxd uses the default context, libirecovery its own */
    test_contexts(NULL, a);
    test_reconnect_while_enumerating(a, NULL);
    libusb_exit(a);
    atomic_store(&stop_guest, 1);
    pthread_join(th, NULL);
}

int main(void) {
    alarm(120); /* a ring or a lock that never ends fails here; the whole test takes a few seconds */
    if (hv_machine_init(&m, 4 << 20) != 0) {
        fprintf(stderr, "no machine\n");
        return 1;
    }
    uint8_t *mem = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mem == MAP_FAILED || hv_machine_add_ram(&m, VMAPPLE_MEM, RAM_SIZE, mem, 0) != 0) {
        fprintf(stderr, "no guest memory\n");
        return 1;
    }
    HvGic *gic = hv_gicv3_create(&m, VMAPPLE_GIC_DIST, VMAPPLE_GIC_REDIST);
    bus = hv_pcie_create(&m, gic, VMAPPLE_PCIE_ECAM, 0x10000000, VMAPPLE_PCIE_MMIO, 0x1fff0000, 32 + VMAPPLE_IRQ_PCIE);
    x = hv_xhci_create(&m, bus);
    port = hv_virtio_usb_create(&m, bus);
    bdif = hv_bdif_create(&m, VMAPPLE_BDOOR, NULL, NULL);
    bdif->usb = port;
    uint64_t cfg = VMAPPLE_PCIE_ECAM + ((uint64_t)x->pci.slot << 15);
    wr32(cfg + 0x10, (uint32_t)BAR);
    wr32(cfg + 0x14, 0);
    wr32(cfg + 0x04, 0x6); /* memory, bus master */

    test_capabilities();
    test_reports();
    test_control_requests();
    test_dma_to_registers();
    test_endpoint_ids();
    test_rings();
    test_virtio_responses();
    test_rom_responses();
    test_libusb();
    printf(failures ? "%d failures\n" : "ok\n", failures);
    return failures != 0;
}
