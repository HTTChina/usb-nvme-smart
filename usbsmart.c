// usbsmart - read NVMe Identify/SMART from a drive behind a JMicron JMS583
// USB-NVMe bridge on macOS, using libusb + UAS (USB Attached SCSI).
// Read-only: only NVMe Identify Controller (0x06, CNS=1) and Get Log Page
// (0x02, LID=0x02) are issued, both with data-in direction.
//
// Endpoint map from UAS Pipe Usage descriptors (alt 1):
//   0x01 OUT  pipe id 1  Command
//   0x82 IN   pipe id 2  Status
//   0x83 IN   pipe id 3  Data-In
//   0x04 OUT  pipe id 4  Data-Out
//
// Run as root so libusb can capture the device from the in-kernel UAS driver:
//   sudo ./jmsuas
// At exit the kernel driver is re-attached via a non-capture reset.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <libusb.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>

#define VID 0x152d
#define PID 0x0583

#define EP_CMD_OUT     0x01
#define EP_STATUS_IN   0x82
#define EP_DATA_IN     0x83
#define EP_DATA_OUT    0x04

static uint16_t g_tag = 1;

struct __attribute__((packed)) uas_cmd_iu {
    uint8_t iu_id;       // 0x01
    uint8_t rsvd1;
    uint16_t tag;        // big-endian
    uint8_t prio_attr;   // simple tag = 0
    uint8_t rsvd5;
    uint8_t len;         // extra CDB length beyond 16 (0 for <=16-byte CDBs)
    uint8_t rsvd7;
    uint8_t lun[8];
    uint8_t cdb[16];
};
struct __attribute__((packed)) uas_sense_iu {
    uint8_t iu_id;       // 0x03
    uint8_t rsvd1;
    uint16_t tag;        // big-endian
    uint16_t status_qual;
    uint8_t status;      // SCSI status (0 = GOOD)
    uint8_t rsvd7[7];
    uint16_t len;        // big-endian sense length
    uint8_t sense[18];
};

static libusb_context *g_ctx;
static IOUSBInterfaceInterface800 **g_intf;
static UInt8 g_pipe_cmd, g_pipe_status, g_pipe_din, g_pipe_dout;

// Open our own IOUSBLib interface client (libusb is only used for device
// capture).  We need IOUSBLib directly because its CreateStreams() is
// required before ReadStreamsPipeTO / WriteStreamsPipeTO work on SuperSpeed.
static int uas_iface_open(uint32_t vid, uint32_t pid)
{
    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBHostInterfaceClassName);
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &it) != KERN_SUCCESS) return -1;
    io_service_t svc, found = 0;
    while ((svc = IOIteratorNext(it))) {
        int v = -1, p = -1, ifn = -1;
        CFTypeRef t;
        t = IORegistryEntryCreateCFProperty(svc, CFSTR("idVendor"), kCFAllocatorDefault, 0);
        if (t) { if (CFGetTypeID(t) == CFNumberGetTypeID()) CFNumberGetValue(t, kCFNumberIntType, &v); CFRelease(t); }
        t = IORegistryEntryCreateCFProperty(svc, CFSTR("idProduct"), kCFAllocatorDefault, 0);
        if (t) { if (CFGetTypeID(t) == CFNumberGetTypeID()) CFNumberGetValue(t, kCFNumberIntType, &p); CFRelease(t); }
        t = IORegistryEntryCreateCFProperty(svc, CFSTR("bInterfaceNumber"), kCFAllocatorDefault, 0);
        if (t) { if (CFGetTypeID(t) == CFNumberGetTypeID()) CFNumberGetValue(t, kCFNumberIntType, &ifn); CFRelease(t); }
        if (v == (int)vid && p == (int)pid && ifn == 0) { found = svc; break; }
        IOObjectRelease(svc);
    }
    IOObjectRelease(it);
    if (!found) { fprintf(stderr, "iface_open: IOUSBHostInterface service not found\n"); return -1; }

    IOCFPlugInInterface **plug = NULL;
    SInt32 score = 0;
    kern_return_t kr = IOCreatePlugInInterfaceForService(found, kIOUSBInterfaceUserClientTypeID,
                                                         kIOCFPlugInInterfaceID, &plug, &score);
    IOObjectRelease(found);
    if (kr != KERN_SUCCESS || !plug) {
        fprintf(stderr, "iface_open: IOCreatePlugInInterfaceForService 0x%x\n", kr);
        return -1;
    }
    IOUSBInterfaceInterface800 **intf = NULL;
    HRESULT hr = (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID800),
                                          (LPVOID *)&intf);
    (*plug)->Release(plug);
    if (hr != S_OK || !intf) {
        fprintf(stderr, "iface_open: QueryInterface 0x%x\n", (unsigned)hr);
        return -1;
    }

    IOReturn ro = (*intf)->USBInterfaceOpenSeize((void *)intf);
    if (ro != kIOReturnSuccess)
        ro = (*intf)->USBInterfaceOpen((void *)intf);
    fprintf(stderr, "iface_open: USBInterfaceOpen r=0x%x\n", ro);
    if (ro != kIOReturnSuccess) {
        (*intf)->Release((void *)intf);
        return -1;
    }

    IOReturn ra = (*intf)->SetAlternateInterface((void *)intf, 1);   // UAS
    fprintf(stderr, "iface_open: SetAlternateInterface(1) r=0x%x\n", ra);
    if (ra != kIOReturnSuccess) {
        (*intf)->USBInterfaceClose((void *)intf);
        (*intf)->Release((void *)intf);
        return -1;
    }

    UInt8 numep = 0;
    (*intf)->GetNumEndpoints((void *)intf, &numep);
    for (UInt8 p = 1; p <= numep; p++) {
        UInt8 dir = 0, num = 0, tt = 0, interval = 0;
        UInt16 maxpkt = 0;
        IOReturn rp = (*intf)->GetPipeProperties((void *)intf, p, &dir, &num, &tt, &maxpkt, &interval);
        if (rp != kIOReturnSuccess) continue;
        UInt8 addr = (UInt8)((dir ? 0x80 : 0x00) | (num & 0x0f));
        fprintf(stderr, "iface_open: pipe %u addr=0x%02x type=%u maxpkt=%u\n", p, addr, tt, maxpkt);
        if (addr == EP_CMD_OUT) g_pipe_cmd = p;
        else if (addr == EP_STATUS_IN) g_pipe_status = p;
        else if (addr == EP_DATA_IN) g_pipe_din = p;
        else if (addr == EP_DATA_OUT) g_pipe_dout = p;
    }
    fprintf(stderr, "iface_open: pipes cmd=%u status=%u din=%u dout=%u\n",
            g_pipe_cmd, g_pipe_status, g_pipe_din, g_pipe_dout);
    if (!g_pipe_cmd || !g_pipe_status || !g_pipe_din || !g_pipe_dout) {
        (*intf)->USBInterfaceClose((void *)intf);
        (*intf)->Release((void *)intf);
        return -1;
    }

    // SuperSpeed UAS: create streams on status / data-in / data-out pipes
    UInt8 sp[] = { g_pipe_status, g_pipe_din, g_pipe_dout };
    for (int i = 0; i < 3; i++) {
        UInt32 maxStreams = 0;
        IOReturn r = (*intf)->SupportsStreams((void *)intf, sp[i], &maxStreams);
        fprintf(stderr, "iface_open: pipe %u SupportsStreams r=0x%x max=%u\n", sp[i], r, maxStreams);
        if (r == kIOReturnSuccess && maxStreams > 0) {
            IOReturn rc = (*intf)->CreateStreams((void *)intf, sp[i], maxStreams);
            fprintf(stderr, "iface_open: pipe %u CreateStreams(%u) r=0x%x\n", sp[i], maxStreams, rc);
        }
    }

    g_intf = intf;
    return 0;
}

static void uas_iface_close(void)
{
    if (g_intf) {
        (*g_intf)->USBInterfaceClose((void *)g_intf);
        (*g_intf)->Release((void *)g_intf);
        g_intf = NULL;
    }
}

// ---- IOUSBLib async pipe layer (with user-space timeouts) ----
struct xfer_state {
    pthread_mutex_t m;
    pthread_cond_t c;
    int done;
    IOReturn result;
    UInt32 size;
};

static CFRunLoopSourceRef g_src;
static CFRunLoopRef g_rl;
static pthread_t g_thr;
static volatile int g_thr_ready;

static void io_callback(void *refcon, IOReturn result, void *arg0)
{
    struct xfer_state *st = (struct xfer_state *)refcon;
    pthread_mutex_lock(&st->m);
    st->result = result;
    st->size = (UInt32)(uintptr_t)arg0;
    st->done = 1;
    pthread_cond_signal(&st->c);
    pthread_mutex_unlock(&st->m);
}

static void *rl_thread_main(void *arg)
{
    (void)arg;
    g_rl = CFRunLoopGetCurrent();
    CFRunLoopAddSource(g_rl, g_src, kCFRunLoopDefaultMode);
    g_thr_ready = 1;
    CFRunLoopRun();
    return NULL;
}

static int async_rl_start(void)
{
    IOReturn r = (*g_intf)->CreateInterfaceAsyncEventSource((void *)g_intf, &g_src);
    fprintf(stderr, "async event source r=0x%x\n", r);
    if (r != kIOReturnSuccess || !g_src) return -1;
    g_thr_ready = 0;
    pthread_create(&g_thr, NULL, rl_thread_main, NULL);
    while (!g_thr_ready) usleep(1000);
    return 0;
}

static void async_rl_stop(void)
{
    if (g_rl) {
        CFRunLoopStop(g_rl);
        pthread_join(g_thr, NULL);
        g_rl = NULL;
    }
    if (g_src) { CFRelease(g_src); g_src = NULL; }
}

static void state_init(struct xfer_state *st)
{
    pthread_mutex_init(&st->m, NULL);
    pthread_cond_init(&st->c, NULL);
    st->done = 0;
    st->result = kIOReturnSuccess;
    st->size = 0;
}
static void state_destroy(struct xfer_state *st)
{
    pthread_mutex_destroy(&st->m);
    pthread_cond_destroy(&st->c);
}

static int state_wait(struct xfer_state *st, int timeout_ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&st->m);
    while (!st->done) {
        if (pthread_cond_timedwait(&st->c, &st->m, &ts) == ETIMEDOUT) break;
    }
    int done = st->done;
    pthread_mutex_unlock(&st->m);
    return done;
}

// Plain (non-stream) pipe transfer, used for the command pipe (0x01)
static int bulk(libusb_device_handle *h, uint8_t ep, void *buf, int len, int timeout_ms,
                const char *what)
{
    (void)h;
    if (!g_intf) return -1;
    UInt8 pipe = 0;
    if (ep == EP_CMD_OUT) pipe = g_pipe_cmd;
    else if (ep == EP_DATA_OUT) pipe = g_pipe_dout;
    else if (ep == EP_STATUS_IN) pipe = g_pipe_status;
    else if (ep == EP_DATA_IN) pipe = g_pipe_din;
    if (!pipe) { fprintf(stderr, "%s: no pipe for ep 0x%02x\n", what, ep); return -1; }

    struct xfer_state st;
    state_init(&st);
    IOReturn r;
    fprintf(stderr, "  [%s] pipe %u %s len=%d...\n", what, pipe, (ep & 0x80) ? "Read" : "Write", len);
    if (ep & 0x80)
        r = (*g_intf)->ReadPipeAsyncTO((void *)g_intf, pipe, buf, (UInt32)len,
                                       (UInt32)timeout_ms, (UInt32)timeout_ms, io_callback, &st);
    else
        r = (*g_intf)->WritePipeAsyncTO((void *)g_intf, pipe, buf, (UInt32)len,
                                        (UInt32)timeout_ms, (UInt32)timeout_ms, io_callback, &st);
    if (r != kIOReturnSuccess) {
        fprintf(stderr, "%s: pipe %u submit r=0x%x\n", what, pipe, r);
        state_destroy(&st);
        return -1;
    }
    int done = state_wait(&st, timeout_ms + 2000);
    if (!done) {
        fprintf(stderr, "%s: pipe %u no callback after %dms, aborting\n", what, pipe, timeout_ms + 2000);
        (*g_intf)->AbortPipe((void *)g_intf, pipe);
        done = state_wait(&st, 3000);
    }
    if (!done) { fprintf(stderr, "%s: pipe %u callback never arrived\n", what, pipe); state_destroy(&st); return -1; }
    IOReturn res = st.result;
    UInt32 sz = st.size;
    state_destroy(&st);
    fprintf(stderr, "  [%s] pipe %u done r=0x%x size=%u\n", what, pipe, res, sz);
    if (res != kIOReturnSuccess) return -1;
    return (ep & 0x80) ? (int)sz : len;
}

// Stream transfer on SuperSpeed UAS pipes (stream_id == UAS tag, 1-based)
static int sbulk(libusb_device_handle *h, uint8_t ep, void *buf, int len,
                 uint32_t stream_id, int timeout_ms, const char *what)
{
    (void)h;
    if (!g_intf) return -1;
    UInt8 pipe = (ep == EP_STATUS_IN) ? g_pipe_status :
                 (ep == EP_DATA_IN) ? g_pipe_din : g_pipe_dout;
    struct xfer_state st;
    state_init(&st);
    IOReturn r;
    fprintf(stderr, "  [%s] %s pipe=%u stream=%u len=%d...\n", what,
            (ep & 0x80) ? "ReadStreams" : "WriteStreams", pipe, stream_id, len);
    if (ep & 0x80)
        r = (*g_intf)->ReadStreamsPipeAsyncTO((void *)g_intf, pipe, stream_id, buf, (UInt32)len,
                                              (UInt32)timeout_ms, (UInt32)timeout_ms, io_callback, &st);
    else
        r = (*g_intf)->WriteStreamsPipeAsyncTO((void *)g_intf, pipe, stream_id, buf, (UInt32)len,
                                               (UInt32)timeout_ms, (UInt32)timeout_ms, io_callback, &st);
    if (r != kIOReturnSuccess) {
        fprintf(stderr, "%s: streams pipe=%u stream=%u submit r=0x%x\n", what, pipe, stream_id, r);
        state_destroy(&st);
        return -1;
    }
    int done = state_wait(&st, timeout_ms + 2000);
    if (!done) {
        fprintf(stderr, "%s: streams pipe=%u stream=%u no callback after %dms, aborting\n",
                what, pipe, stream_id, timeout_ms + 2000);
        (*g_intf)->AbortStreamsPipe((void *)g_intf, pipe, stream_id);
        done = state_wait(&st, 3000);
    }
    if (!done) { fprintf(stderr, "%s: streams pipe=%u callback never arrived\n", what, pipe); state_destroy(&st); return -1; }
    IOReturn res = st.result;
    UInt32 sz = st.size;
    state_destroy(&st);
    fprintf(stderr, "  [%s] streams pipe=%u done r=0x%x size=%u\n", what, pipe, res, sz);
    if (res != kIOReturnSuccess) return -1;
    return (ep & 0x80) ? (int)sz : len;
}

// Read a UAS status-pipe IU (sense/status/ready/response) on a stream.
static int read_iu_s(libusb_device_handle *h, struct uas_sense_iu *siu, uint32_t stream_id,
                     int timeout_ms, const char *what)
{
    memset(siu, 0, sizeof *siu);
    int r = sbulk(h, EP_STATUS_IN, siu, sizeof *siu, stream_id, timeout_ms, what);
    if (r < 0) return -1;
    if (r < 8) { fprintf(stderr, "%s: status IU too short (%d bytes)\n", what, r); return -1; }
    uint16_t rtag = (uint16_t)((siu->tag << 8) | (siu->tag >> 8));
    fprintf(stderr, "  [%s] IU id=0x%02x tag=%u status=0x%02x\n",
            what, siu->iu_id, rtag, siu->status);
    return 0;
}

static int check_status_iu(const struct uas_sense_iu *siu, uint16_t tag, const char *what)
{
    uint16_t rtag = (uint16_t)((siu->tag << 8) | (siu->tag >> 8));
    if (siu->iu_id != 0x03 || rtag != tag) {
        fprintf(stderr, "%s: expected STATUS IU (0x03) tag=%u, got iu_id=0x%02x tag=%u\n",
                what, tag, siu->iu_id, rtag);
        return -1;
    }
    if (siu->status != 0) {
        uint16_t slen = (uint16_t)((siu->len << 8) | (siu->len >> 8));
        fprintf(stderr, "%s: SCSI status=0x%x sense_len=%u sense:", what, siu->status, slen);
        for (int i = 0; i < 18 && i < slen; i++) fprintf(stderr, " %02x", siu->sense[i]);
        fprintf(stderr, "\n");
        return -1;
    }
    return 0;
}

static int g_no_ready_iu = 0;

// dir: 0 = no data, 1 = data-in, 2 = data-out
// UAS with USB streams: command IU on the command pipe (no stream), tag T;
// status/data pipes use stream id T.  Device announces READ_READY(0x06) /
// WRITE_READY(0x07) on the status stream before data moves.
static int uas_scsi(libusb_device_handle *h, const uint8_t *cdb, int cdb_len,
                    void *buf, int len, int dir, const char *what)
{
    struct uas_cmd_iu iu;
    memset(&iu, 0, sizeof iu);
    uint32_t tag = (uint32_t)((g_tag++ % 31) + 1);   // 1..31, tag == stream id
    iu.iu_id = 0x01;
    iu.tag = (uint16_t)(((tag & 0xff) << 8) | ((tag >> 8) & 0xff));
    iu.prio_attr = 0;           // simple tag
    iu.len = 0;                 // <=16-byte CDB
    memcpy(iu.cdb, cdb, cdb_len);

    int r = bulk(h, EP_CMD_OUT, &iu, sizeof iu, 5000, what);
    if (r != (int)sizeof iu) return -1;

    struct uas_sense_iu siu;
    int data_done = (dir == 0);
    int status_done = 0, status_ok = 0;

    for (int iter = 0; iter < 6 && !(status_done && data_done); iter++) {
        if (!status_done) {
            int iuid = -1;
            int wait_ms = iter == 0 ? 2500 : 10000;
            // This JMS583 sends no READ_READY/WRITE_READY IUs: after the first timeout
            // skip waiting for a ready IU and move the data phase directly.
            int try_ready = !(iter == 0 && g_no_ready_iu);
            if (try_ready && read_iu_s(h, &siu, tag, wait_ms, what) == 0) {
                uint16_t rtag = (uint16_t)((siu.tag << 8) | (siu.tag >> 8));
                iuid = siu.iu_id;
                if (rtag != tag)
                    fprintf(stderr, "%s: WARN IU tag=%u expected %u\n", what, rtag, tag);
                if (iuid == 0x03) {
                    status_ok = (check_status_iu(&siu, tag, what) == 0);
                    status_done = 1;
                } else if (iuid == 0x04) {
                    fprintf(stderr, "%s: RESPONSE IU code=0x%02x\n", what, siu.sense[0]);
                    return -1;
                } else if (iuid != 0x06 && iuid != 0x07) {
                    fprintf(stderr, "%s: unexpected IU 0x%02x (tag %u)\n", what, iuid, rtag);
                }
            } else if (try_ready && iter == 0) {
                fprintf(stderr, "%s: no READY IU within 2.5s; doing data phase directly\n", what);
                g_no_ready_iu = 1;
            }
            // READ_READY(0x06) / WRITE_READY(0x07) / no IU seen: move the data now
            if (!data_done && (iuid == 0x06 || iuid == 0x07 || iuid == -1)) {
                int xr;
                if (dir == 1) xr = sbulk(h, EP_DATA_IN, buf, len, tag, 10000, what);
                else          xr = sbulk(h, EP_DATA_OUT, buf, len, tag, 10000, what);
                if (xr < 0) return -1;
                if (xr != len) {
                    fprintf(stderr, "%s: short data got=%d want=%d\n", what, xr, len);
                    return -1;
                }
                data_done = 1;
            }
        } else if (!data_done) {
            // STATUS IU arrived before the data phase (data still buffered in the pipe)
            int xr;
            if (dir == 1) xr = sbulk(h, EP_DATA_IN, buf, len, tag, 10000, what);
            else          xr = sbulk(h, EP_DATA_OUT, buf, len, tag, 10000, what);
            if (xr < 0) return -1;
            if (xr != len) {
                fprintf(stderr, "%s: short data got=%d want=%d\n", what, xr, len);
                return -1;
            }
            data_done = 1;
        }
    }
    if (!status_done) {
        fprintf(stderr, "%s: no STATUS IU received\n", what);
        return -1;
    }
    return status_ok ? 0 : -1;
}

// JMicron JMS583 NVMe admin pass-through via SCSI vendor commands (0xA1)
static int jms_admin(libusb_device_handle *h, const char *tag, uint8_t opcode, uint32_t nsid,
                     uint32_t cdw10, uint32_t cdw11, uint32_t cdw12,
                     uint32_t cdw13, uint32_t cdw14, uint32_t cdw15,
                     void *buf, uint32_t size, int dir)
{
    uint8_t cdb[12];
    // 1) NVM Command Set Payload (512 bytes out)
    uint32_t nvm[128];
    memset(nvm, 0, sizeof nvm);
    nvm[0] = 0x454d564e;      // 'NVME' little-endian signature
    nvm[2] = opcode;
    nvm[3] = nsid;
    nvm[12] = cdw10; nvm[13] = cdw11; nvm[14] = cdw12;
    nvm[15] = cdw13; nvm[16] = cdw14; nvm[17] = cdw15;
    memset(cdb, 0, sizeof cdb);
    cdb[0] = 0xA1; cdb[1] = 0x80 | 0x0; cdb[3] = 0x00; cdb[4] = 0x02; cdb[5] = 0x00;
    if (uas_scsi(h, cdb, 12, nvm, 512, 2, "setcmd") < 0) return -1;

    // 2) DMA or Non-Data phase
    memset(cdb, 0, sizeof cdb);
    cdb[0] = 0xA1;
    cdb[1] = 0x80 | (dir == 0 ? 0x1 : dir == 1 ? 0x2 : 0x3);
    cdb[3] = (size >> 16) & 0xff;
    cdb[4] = (size >> 8) & 0xff;
    cdb[5] = size & 0xff;
    if (uas_scsi(h, cdb, 12, buf, size, dir, "data") < 0) return -1;

    // 3) Return Response Information
    memset(cdb, 0, sizeof cdb);
    cdb[0] = 0xA1; cdb[1] = 0x80 | 0xF; cdb[3] = 0x00; cdb[4] = 0x02; cdb[5] = 0x00;
    uint32_t reply[128];
    memset(reply, 0, sizeof reply);
    if (uas_scsi(h, cdb, 12, reply, 512, 1, "reply") < 0) return -1;
    if (reply[0] != 0x454d564e) {
        fprintf(stderr, "%s: bad reply signature 0x%08x\n", tag, reply[0]);
        return -1;
    }
    uint32_t status = reply[5] >> 17;
    if (status) {
        fprintf(stderr, "%s: NVMe command failed, status field 0x%04x (SC=0x%02x SCT=0x%02x)\n",
                tag, status, (status >> 1) & 0xff, (status >> 8) & 0x7);
        return -1;
    }
    return 0;
}

static unsigned __int128 u128le(const uint8_t *p)
{
    unsigned __int128 v = 0;
    for (int i = 15; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}
static void fmt_u128(unsigned __int128 v, char *out, size_t n)
{
    char tmp[64]; int i = 0;
    if (v == 0) tmp[i++] = '0';
    while (v > 0 && i < (int)sizeof tmp - 1) { tmp[i++] = '0' + (int)(v % 10); v /= 10; }
    int j = 0;
    while (i > 0 && j < (int)n - 1) out[j++] = tmp[--i];
    out[j] = 0;
}
static void put_u128(char *buf, size_t bufsz, const char *label, unsigned __int128 v, const char *suffix)
{
    char num[48]; fmt_u128(v, num, sizeof num);
    snprintf(buf + strlen(buf), bufsz - strlen(buf), "%s%s%s", label, num, suffix);
}

int main(int argc, char **argv)
{
    int verbose = (argc > 1 && !strcmp(argv[1], "-v"));
    int no_reattach = (argc > 1 && !strcmp(argv[1], "--no-reattach"));

    libusb_context *ctx = NULL;
    if (libusb_init(&ctx) < 0) { fprintf(stderr, "libusb_init failed\n"); return 1; }
    g_ctx = ctx;
    libusb_set_option(ctx, LIBUSB_OPTION_LOG_LEVEL,
                      verbose ? LIBUSB_LOG_LEVEL_DEBUG : LIBUSB_LOG_LEVEL_WARNING);

    libusb_device **list = NULL;
    ssize_t n = libusb_get_device_list(ctx, &list);
    libusb_device *dev = NULL;
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor dd;
        libusb_get_device_descriptor(list[i], &dd);
        if (dd.idVendor == VID && dd.idProduct == PID) { dev = list[i]; break; }
    }
    if (!dev) { fprintf(stderr, "device 152d:0583 not found\n"); return 1; }

    libusb_device_handle *h = NULL;
    int r = libusb_open(dev, &h);
    if (r < 0) { fprintf(stderr, "libusb_open: %s\n", libusb_error_name(r)); return 1; }
    int kda = libusb_kernel_driver_active(h, 0);
    fprintf(stderr, "kernel_driver_active=%d\n", kda);
    r = libusb_detach_kernel_driver(h, 0);
    fprintf(stderr, "capture(detach)=%d (%s)\n", r, libusb_error_name(r));
    if (r < 0) {
        fprintf(stderr, "need root (or com.apple.vm.device-access entitlement) for USB device capture\n");
        return 1;
    }
    // Do not claim via libusb: we open the interface directly with IOUSBLib
    // so that CreateStreams() can be called (libusb does not call it).
    if (uas_iface_open(VID, PID) != 0) return 1;
    if (async_rl_start() != 0) return 1;

    // Identify Controller (CNS=1)
    uint8_t idbuf[4096];
    memset(idbuf, 0, sizeof idbuf);
    int id_ok = (jms_admin(h, "identify", 0x06, 0, 0x00000001, 0, 0, 0, 0, 0, idbuf, 4096, 1) == 0);
    if (id_ok) {
        char sn[21] = {0}, mn[41] = {0}, fr[9] = {0};
        memcpy(sn, idbuf + 4, 20);
        memcpy(mn, idbuf + 24, 40);
        memcpy(fr, idbuf + 64, 8);
        printf("=== NVMe Identify Controller ===\n");
        printf("Model:            %s\n", mn);
        printf("Serial Number:    %s\n", sn);
        printf("Firmware Rev:     %s\n", fr);
        printf("VID:              0x%04x  SSVID: 0x%04x\n",
               idbuf[0] | (idbuf[1] << 8), idbuf[2] | (idbuf[3] << 8));
        // NVMe Identify Controller: OACS @256, WCTEMP @266, CCTEMP @268
        unsigned wct = idbuf[266] | (idbuf[267] << 8);
        unsigned cct = idbuf[268] | (idbuf[269] << 8);
        printf("Warning Temp:      %u K (%.0f C)  Critical Temp: %u K (%.0f C)\n",
               wct, wct ? (double)wct - 273.15 : 0.0, cct, cct ? (double)cct - 273.15 : 0.0);
        printf("MDTS:              %u (max %u x 4096 bytes)\n",
               idbuf[77], idbuf[77] ? (1u << idbuf[77]) : 0);
    }

    // Get Log Page: SMART / Health Information (LID=0x02, 512 bytes)
    uint8_t log[512];
    memset(log, 0, sizeof log);
    uint32_t cdw10 = 0x02 | (((512 / 4) - 1) << 16);
    int ok = (jms_admin(h, "smartlog", 0x02, 0xffffffff, cdw10, 0, 0, 0, 0, 0, log, 512, 1) == 0);

    if (ok) {
        uint8_t crit = log[0];
        uint16_t tempK = log[1] | (log[2] << 8);
        uint8_t spare = log[3], spare_thr = log[4], pct_used = log[5];
        // NVMe SMART/Health log layout: bytes 6..31 reserved, counters start at 32
        unsigned __int128 dur = u128le(log + 32), duw = u128le(log + 48);
        unsigned __int128 hrc = u128le(log + 64), hwc = u128le(log + 80);
        unsigned __int128 cbt = u128le(log + 96), pcyc = u128le(log + 112);
        unsigned __int128 poh = u128le(log + 128), unsafe = u128le(log + 144);
        unsigned __int128 media_err = u128le(log + 160), err_entries = u128le(log + 176);
        uint32_t warn_time = log[192] | (log[193] << 8) | (log[194] << 16) | ((uint32_t)log[195] << 24);
        uint32_t crit_time = log[196] | (log[197] << 8) | (log[198] << 16) | ((uint32_t)log[199] << 24);
        uint16_t ts1 = log[200] | (log[201] << 8), ts2 = log[202] | (log[203] << 8);

        printf("\n=== NVMe SMART / Health Information ===\n");
        printf("Critical Warning:       0x%02x", crit);
        if (crit & 0x01) printf(" [available spare below threshold]");
        if (crit & 0x02) printf(" [temperature threshold exceeded]");
        if (crit & 0x04) printf(" [reliability degraded]");
        if (crit & 0x08) printf(" [read-only mode]");
        if (crit & 0x10) printf(" [volatile memory backup failed]");
        printf("\n");
        printf("Temperature:            %u K (%.0f C)\n", tempK, (double)tempK - 273.15);
        printf("Available Spare:        %u%% (threshold %u%%)\n", spare, spare_thr);
        printf("Percentage Used:        %u%%\n", pct_used);

        char line[256];
        {
            long double dur_tb = (long double)dur * 512000.0L / 1e12L;
            snprintf(line, sizeof line, "Data Units Read:        ");
            put_u128(line, sizeof line, "", dur, " units");
            snprintf(line + strlen(line), sizeof line - strlen(line), " (~%.2Lf TB)", dur_tb);
            printf("%s\n", line);
        }
        {
            long double duw_tb = (long double)duw * 512000.0L / 1e12L;
            snprintf(line, sizeof line, "Data Units Written:     ");
            put_u128(line, sizeof line, "", duw, " units");
            snprintf(line + strlen(line), sizeof line - strlen(line), " (~%.2Lf TB)", duw_tb);
            printf("%s\n", line);
        }
        snprintf(line, sizeof line, "Host Read Commands:     "); put_u128(line, sizeof line, "", hrc, ""); printf("%s\n", line);
        snprintf(line, sizeof line, "Host Write Commands:    "); put_u128(line, sizeof line, "", hwc, ""); printf("%s\n", line);
        snprintf(line, sizeof line, "Controller Busy Time:   "); put_u128(line, sizeof line, "", cbt, " minutes"); printf("%s\n", line);
        snprintf(line, sizeof line, "Power Cycles:           "); put_u128(line, sizeof line, "", pcyc, ""); printf("%s\n", line);
        snprintf(line, sizeof line, "Power On Hours:         "); put_u128(line, sizeof line, "", poh, " hours"); printf("%s\n", line);
        snprintf(line, sizeof line, "Unsafe Shutdowns:       "); put_u128(line, sizeof line, "", unsafe, ""); printf("%s\n", line);
        snprintf(line, sizeof line, "Media/Data Integrity:   "); put_u128(line, sizeof line, "", media_err, " errors"); printf("%s\n", line);
        snprintf(line, sizeof line, "Error Log Entries:      "); put_u128(line, sizeof line, "", err_entries, ""); printf("%s\n", line);
        printf("Warning Temp Time:      %u minutes\n", warn_time);
        printf("Critical Temp Time:     %u minutes\n", crit_time);
        printf("Temp Sensor 1:          %u K (%.0f C)\n", ts1, (double)ts1 - 273.15);
        printf("Temp Sensor 2:          %u K (%.0f C)\n", ts2, (double)ts2 - 273.15);

        printf("\n(raw first 224 bytes)\n");
        for (int i = 0; i < 224; i++) printf("%02x%s", log[i], (i % 16 == 15) ? "\n" : " ");
    }

    async_rl_stop();
    uas_iface_close();
    libusb_close(h);

    if (!no_reattach) {
        // Give the kernel back: reopen (no capture) and reset to re-enumerate so
        // IOUSBMassStorageUASDriver binds again and /dev/disk5 comes back.
        libusb_device_handle *rh = NULL;
        if (libusb_open(dev, &rh) == 0) {
            int rr = libusb_reset_device(rh);
            fprintf(stderr, "reattach reset_device=%d (%s)\n", rr, libusb_error_name(rr));
            libusb_close(rh);
        }
    }

    libusb_free_device_list(list, 1);
    libusb_exit(ctx);
    return ok ? 0 : 2;
}
