#include "app_mdns.h"

#include "app_core.h"
#include "app_head.h"
#include "app_settings.h"
#include "app_health.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <esp_heap_caps.h>
static const char *TAG = "app/mdns";


/*
 * Allocation-failure attribution (BLOCKER B). The mDNS send path reports
 * errno=ENOMEM while a DVP camera stream is running, but /health's
 * internal_free_bytes stays ~9.8 KiB — the general internal pool is not
 * exhausted, so the ENOMEM must come from a specific allocation failing
 * (DMA-capable internal, or the lwIP/WiFi TX path). heap_caps has a single
 * process-wide failed-alloc hook; register it here and store the last
 * failure (ISR-safe: no logging from the hook). The mDNS send-failure path
 * prints the stored attribution + live heap state, so one log line names
 * the exact allocation that is starving.
 */

static volatile uint32_t s_alloc_fail_count;
static volatile size_t s_alloc_fail_size;
static volatile uint32_t s_alloc_fail_caps;
static volatile const char *s_alloc_fail_fn;

static void alloc_failed_hook(size_t size, uint32_t caps, const char *function_name)
{
    s_alloc_fail_count++;
    s_alloc_fail_size = size;
    s_alloc_fail_caps = caps;
    s_alloc_fail_fn = function_name;
}

static void dump_alloc_failure(const char *where)
{
    uint32_t count = s_alloc_fail_count;
    uint32_t caps = s_alloc_fail_caps;
    const char *fn = s_alloc_fail_fn;
    ESP_LOGW(TAG,
             "%s: alloc-fail count=%u last={size=%u caps=0x%x%s%s%s fn=%s} "
             "heap internal=%u largest=%u dma_internal=%u",
             where,
             (unsigned)count, (unsigned)s_alloc_fail_size, (unsigned)caps,
             (caps & MALLOC_CAP_INTERNAL) ? " INTERNAL" : "",
             (caps & MALLOC_CAP_DMA) ? " DMA" : "",
             (caps & MALLOC_CAP_SPIRAM) ? " SPIRAM" : "",
             fn != NULL ? fn : "?",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024u),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024u),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) / 1024u));
}

/*
 * mDNS responder mirroring crates/stackchan-firmware/src/net/mdns.rs and
 * crates/stackchan-net/src/mdns_pose.rs:
 *
 *   - joins 224.0.0.251:5353, announces on every Wi-Fi link-up
 *   - A     <hostname>.local                    -> station IPv4
 *   - PTR   _stackchan._tcp.local               -> instance name
 *   - SRV   <hostname>._stackchan._tcp.local    -> prio 0 weight 0 port 80
 *           target <hostname>.local
 *   - TXT   <hostname>._stackchan._tcp.local    -> txtvers=1, version=..,
 *           path=/, mcp=/mcp, kai=1, yaw=<deg>, pitch=<deg>
 *   - inherited queries (A/ANY for hostname, PTR/ANY for service) get the
 *     same 4-answer payload with the request's transaction id
 *   - PoseAnnouncer throttles unsolicited updates: min interval 100 ms,
 *     heartbeat 1 s, per-axis deadband 0.1 deg
 *   - follower: when behavior.follower_leader_hostname is set, inbound
 *     leader TXT responses carrying yaw= + pitch= drive a 1500 ms LookAt

 */


static const char *MDNS_GROUP = "224.0.0.251";
static const uint16_t MDNS_PORT = 5353;
static const uint32_t MDNS_TTL_SECS = 120;
#define MAX_DNS_BYTES 512
static const uint16_t ADVERTISED_HTTP_PORT = 80;
/* Mirrors stackchan-firmware's CARGO_PKG_VERSION advertised in the TXT. */
static const char *MDNS_VERSION = "0.116.1";

/* PoseAnnouncer constants (stackchan_net::mdns_pose). */
#define POSE_PUBLISH_MIN_INTERVAL_MS 100u
#define POSE_HEARTBEAT_INTERVAL_MS 1000u
#define POSE_DEADBAND_DEG 0.1f
#define FOLLOWER_HOLD_MS 1500u /* POSE_HEARTBEAT_INTERVAL_MS * 3 / 2 */

typedef struct {
    float pan_deg;
    float tilt_deg;
} pose_t;

typedef struct {
    bool has_last;
    pose_t last;
    uint32_t last_ms;
} pose_announcer_t;

static char s_hostname[64];
static char s_leader[64];
static volatile bool s_link_up;
static char s_ip[20];
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;

/* Single task owns these; static keeps them off the task stack. */
static uint8_t s_rx[MAX_DNS_BYTES];
static uint8_t s_tx[MAX_DNS_BYTES];

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xff);
}

/* ---- PoseAnnouncer -------------------------------------------------- */

static bool announcer_should_publish(const pose_announcer_t *a, pose_t cur, uint32_t now_ms)
{
    if (!a->has_last) return true;
    uint32_t elapsed = now_ms - a->last_ms;
    if (elapsed >= POSE_HEARTBEAT_INTERVAL_MS) return true;
    if (elapsed < POSE_PUBLISH_MIN_INTERVAL_MS) return false;
    float dyaw = fabsf(cur.pan_deg - a->last.pan_deg);
    float dpitch = fabsf(cur.tilt_deg - a->last.tilt_deg);
    return dyaw >= POSE_DEADBAND_DEG || dpitch >= POSE_DEADBAND_DEG;
}

static void announcer_record(pose_announcer_t *a, pose_t cur, uint32_t now_ms)
{
    a->has_last = true;
    a->last = cur;
    a->last_ms = now_ms;
}

static uint32_t now_ms32(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static pose_t current_pose(void)
{
    pose_t p = {0.0f, 0.0f};
    app_head_get_target(&p.pan_deg, &p.tilt_deg);
    if (!isfinite(p.pan_deg)) p.pan_deg = 0.0f;
    if (!isfinite(p.tilt_deg)) p.tilt_deg = 0.0f;
    return p;
}

/* ---- DNS encoding --------------------------------------------------- */

static int write_label(uint8_t *out, int cap, int off, const char *label, size_t len)
{
    if (len == 0 || len > 63) return -1;
    if (off + 1 + (int)len > cap) return -1;
    out[off] = (uint8_t)len;
    memcpy(out + off + 1, label, len);
    return off + 1 + (int)len;
}

static int write_name(uint8_t *out, int cap, int off, const char **labels, int count)
{
    for (int i = 0; i < count; ++i) {
        off = write_label(out, cap, off, labels[i], strlen(labels[i]));
        if (off < 0) return -1;
    }
    if (off + 1 > cap) return -1;
    out[off++] = 0;
    return off;
}

static int write_record_header(uint8_t *out, int cap, int off, uint16_t rrtype,
                               bool cache_flush, uint32_t ttl)
{
    if (off + 8 > cap) return -1;
    put_be16(out + off, rrtype);
    put_be16(out + off + 2, cache_flush ? 0x8001u : 0x0001u);
    out[off + 4] = (uint8_t)(ttl >> 24);
    out[off + 5] = (uint8_t)(ttl >> 16);
    out[off + 6] = (uint8_t)(ttl >> 8);
    out[off + 7] = (uint8_t)ttl;
    return off + 8;
}

static int write_txt_string(uint8_t *out, int cap, int off, const char *s)
{
    size_t len = strlen(s);
    if (len > 255) return -1;
    if (off + 1 + (int)len > cap) return -1;
    out[off] = (uint8_t)len;
    memcpy(out + off + 1, s, len);
    return off + 1 + (int)len;
}

static void backfill_rdlen(uint8_t *out, int rdlen_off, int rdata_start, int off)
{
    put_be16(out + rdlen_off, (uint16_t)(off - rdata_start));
}

static int write_ptr_answer(uint8_t *out, int cap, int off, const char *hostname)
{
    static const char *svc[3] = {"_stackchan", "_tcp", "local"};
    off = write_name(out, cap, off, svc, 3);
    if (off < 0) return -1;
    off = write_record_header(out, cap, off, 12, false, MDNS_TTL_SECS);
    if (off < 0) return -1;
    if (off + 2 > cap) return -1;
    int rdlen_off = off;
    off += 2;
    int rdata_start = off;
    const char *inst[4] = {hostname, "_stackchan", "_tcp", "local"};
    off = write_name(out, cap, off, inst, 4);
    if (off < 0) return -1;
    backfill_rdlen(out, rdlen_off, rdata_start, off);
    return off;
}

static int write_srv_answer(uint8_t *out, int cap, int off, const char *hostname, uint16_t port)
{
    const char *inst[4] = {hostname, "_stackchan", "_tcp", "local"};
    off = write_name(out, cap, off, inst, 4);
    if (off < 0) return -1;
    off = write_record_header(out, cap, off, 33, true, MDNS_TTL_SECS);
    if (off < 0) return -1;
    if (off + 2 > cap) return -1;
    int rdlen_off = off;
    off += 2;
    int rdata_start = off;
    if (off + 6 > cap) return -1;
    put_be16(out + off, 0); /* priority */
    put_be16(out + off + 2, 0); /* weight */
    put_be16(out + off + 4, port);
    off += 6;
    const char *target[2] = {hostname, "local"};
    off = write_name(out, cap, off, target, 2);
    if (off < 0) return -1;
    backfill_rdlen(out, rdlen_off, rdata_start, off);
    return off;
}

static int write_txt_answer(uint8_t *out, int cap, int off, const char *hostname, pose_t pose)
{
    const char *inst[4] = {hostname, "_stackchan", "_tcp", "local"};
    off = write_name(out, cap, off, inst, 4);
    if (off < 0) return -1;
    off = write_record_header(out, cap, off, 16, true, MDNS_TTL_SECS);
    if (off < 0) return -1;
    if (off + 2 > cap) return -1;
    int rdlen_off = off;
    off += 2;
    int rdata_start = off;

    char version_kv[40];
    snprintf(version_kv, sizeof(version_kv), "version=%s", MDNS_VERSION);
    char yaw_kv[64];
    char pitch_kv[64];
    snprintf(yaw_kv, sizeof(yaw_kv), "yaw=%.1f", (double)pose.pan_deg);
    snprintf(pitch_kv, sizeof(pitch_kv), "pitch=%.1f", (double)pose.tilt_deg);

    const char *keys[7] = {"txtvers=1", version_kv, "path=/", "mcp=/mcp", "kai=1",
                           yaw_kv, pitch_kv};
    for (int i = 0; i < 7; ++i) {
        off = write_txt_string(out, cap, off, keys[i]);
        if (off < 0) return -1;
    }
    backfill_rdlen(out, rdlen_off, rdata_start, off);
    return off;
}

static int write_a_answer(uint8_t *out, int cap, int off, const char *hostname,
                          const uint8_t ip[4])
{
    const char *host[2] = {hostname, "local"};
    off = write_name(out, cap, off, host, 2);
    if (off < 0) return -1;
    off = write_record_header(out, cap, off, 1, true, MDNS_TTL_SECS);
    if (off < 0) return -1;
    if (off + 6 > cap) return -1;
    put_be16(out + off, 4);
    off += 2;
    memcpy(out + off, ip, 4);
    return off + 4;
}

static int build_announcement(uint8_t *out, int cap, uint16_t txid, const char *hostname,
                              const uint8_t ip[4], pose_t pose)
{
    if (cap < 12) return -1;
    put_be16(out, txid);
    put_be16(out + 2, 0x8400); /* QR=1, AA=1 */
    put_be16(out + 4, 0);      /* qdcount */
    put_be16(out + 6, 4);      /* ancount = PTR + SRV + TXT + A */
    put_be16(out + 8, 0);
    put_be16(out + 10, 0);
    int off = 12;
    off = write_ptr_answer(out, cap, off, hostname);
    if (off < 0) return -1;
    off = write_srv_answer(out, cap, off, hostname, ADVERTISED_HTTP_PORT);
    if (off < 0) return -1;
    off = write_txt_answer(out, cap, off, hostname, pose);
    if (off < 0) return -1;
    off = write_a_answer(out, cap, off, hostname, ip);
    if (off < 0) return -1;
    return off;
}

/* ---- DNS parsing ---------------------------------------------------- */

/* Query-name reader for classify_query: bails on compression pointers,
 * matching Rust net/mdns.rs::read_qname. Returns the offset just past the
 * root label, or -1. */
static int read_qname(const uint8_t *msg, int len, int off, char *out, size_t cap)
{
    size_t out_len = 0;
    while (1) {
        if (off >= len) return -1;
        uint8_t l = msg[off];
        if (l == 0) {
            out[out_len] = '\0';
            return off + 1;
        }
        if ((l & 0xC0) != 0) return -1;
        if (off + 1 + (int)l > len) return -1;
        if (out_len > 0) {
            if (out_len + 1 >= cap) return -1;
            out[out_len++] = '.';
        }
        if (out_len + l >= cap) return -1;
        memcpy(out + out_len, msg + off + 1, l);
        out_len += l;
        off += 1 + l;
    }
}

/* Name reader with RFC 1035 compression-pointer support (follower side),
 * mirroring stackchan_net::mdns_pose::read_name. */
static int read_name(const uint8_t *msg, int len, int start, char *out, size_t cap, int *next_off)
{
    size_t out_len = 0;
    int off = start;
    int end_off = -1;
    int hops = 0;
    while (1) {
        if (off >= len) return -1;
        uint8_t b = msg[off];
        if (b == 0) {
            out[out_len] = '\0';
            *next_off = end_off >= 0 ? end_off : off + 1;
            return 0;
        }
        if ((b & 0xC0) == 0xC0) {
            if (off + 1 >= len) return -1;
            if (++hops > 8) return -1;
            if (end_off < 0) end_off = off + 2;
            off = ((int)(b & 0x3F) << 8) | msg[off + 1];
            continue;
        }
        if ((b & 0xC0) != 0) return -1;
        int l = b;
        if (off + 1 + l > len) return -1;
        if (out_len > 0) {
            if (out_len + 1 >= cap) return -1;
            out[out_len++] = '.';
        }
        if (out_len + (size_t)l >= cap) return -1;
        memcpy(out + out_len, msg + off + 1, (size_t)l);
        out_len += (size_t)l;
        off += 1 + l;
    }
}

typedef enum {
    QUERY_NONE = 0,
    QUERY_HOST_A,
    QUERY_SERVICE_PTR,
} query_kind_t;

static bool matches_local_hostname(const char *qname, const char *hostname)
{
    const char *dot = strchr(qname, '.');
    if (dot == NULL) return false;
    size_t host_len = (size_t)(dot - qname);
    if (strlen(hostname) != host_len) return false;
    if (strncasecmp(qname, hostname, host_len) != 0) return false;
    return strcasecmp(dot + 1, "local") == 0;
}

static query_kind_t classify_query(const uint8_t *msg, int len, const char *hostname)
{
    if (len < 12) return QUERY_NONE;
    if (be16(msg + 4) == 0) return QUERY_NONE;
    char qname[128];
    int after = read_qname(msg, len, 12, qname, sizeof(qname));
    if (after < 0) return QUERY_NONE;
    if (after + 4 > len) return QUERY_NONE;
    uint16_t qtype = be16(msg + after);
    if ((qtype == 1 || qtype == 255) && matches_local_hostname(qname, hostname)) {
        return QUERY_HOST_A;
    }
    if ((qtype == 12 || qtype == 255) && strcasecmp(qname, "_stackchan._tcp.local") == 0) {
        return QUERY_SERVICE_PTR;
    }
    return QUERY_NONE;
}

static bool is_leader_txt_name(const char *name, const char *leader)
{
    const char *dot = strchr(name, '.');
    if (dot == NULL) return false;
    size_t host_len = (size_t)(dot - name);
    if (strlen(leader) != host_len) return false;
    if (strncasecmp(name, leader, host_len) != 0) return false;
    return strcasecmp(dot + 1, "_stackchan._tcp.local") == 0;
}

static bool parse_f32_token(const char *s, float *out)
{
    if (s[0] == '\0' || isspace((unsigned char)s[0])) return false;
    char *end = NULL;
    errno = 0;
    float v = strtof(s, &end);
    if (end == s || *end != '\0') return false;
    *out = v;
    return true;
}

static bool extract_pose_from_txt_rdata(const uint8_t *rdata, int rdlen, float *pan, float *tilt)
{
    bool have_yaw = false;
    bool have_pitch = false;
    float yaw = 0.0f;
    float pitch = 0.0f;
    int i = 0;
    while (i < rdlen) {
        int l = rdata[i];
        i += 1;
        if (i + l > rdlen) return false;
        char s[256];
        if (l > 0 && l < (int)sizeof(s)) {
            memcpy(s, rdata + i, (size_t)l);
            s[l] = '\0';
            if (!have_yaw && strncmp(s, "yaw=", 4) == 0) {
                float v;
                if (parse_f32_token(s + 4, &v)) {
                    yaw = v;
                    have_yaw = true;
                }
            } else if (!have_pitch && strncmp(s, "pitch=", 6) == 0) {
                float v;
                if (parse_f32_token(s + 6, &v)) {
                    pitch = v;
                    have_pitch = true;
                }
            }
        }
        i += l;
    }
    if (!have_yaw || !have_pitch) return false;
    *pan = yaw;
    *tilt = pitch;
    return true;
}

static bool parse_response_pose(const uint8_t *msg, int len, const char *leader, float *pan,
                                float *tilt)
{
    if (len < 12) return false;
    if ((msg[2] & 0x80) == 0) return false;
    int qdcount = be16(msg + 4);
    int ancount = be16(msg + 6);
    if (ancount == 0) return false;
    int off = 12;
    for (int i = 0; i < qdcount; ++i) {
        char name[128];
        int after = 0;
        if (read_name(msg, len, off, name, sizeof(name), &after) != 0) return false;
        off = after + 4;
        if (off > len) return false;
    }
    for (int i = 0; i < ancount; ++i) {
        char name[128];
        int after = 0;
        if (read_name(msg, len, off, name, sizeof(name), &after) != 0) return false;
        if (after + 10 > len) return false;
        uint16_t rtype = be16(msg + after);
        int rdlength = be16(msg + after + 8);
        int rdata_start = after + 10;
        int rdata_end = rdata_start + rdlength;
        if (rdata_end > len) return false;
        if (rtype == 16 && is_leader_txt_name(name, leader)) {
            return extract_pose_from_txt_rdata(msg + rdata_start, rdlength, pan, tilt);
        }
        off = rdata_end;
    }
    return false;
}

/* ---- Socket plumbing ------------------------------------------------ */

static bool parse_ipv4(const char *ip, uint8_t out[4])
{
    unsigned a, b, c, d;
    if (ip == NULL) return false;
    if (sscanf(ip, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return false;
    if (a > 255 || b > 255 || c > 255 || d > 255) return false;
    out[0] = (uint8_t)a;
    out[1] = (uint8_t)b;
    out[2] = (uint8_t)c;
    out[3] = (uint8_t)d;
    return true;
}

static int send_to_group(int fd, const uint8_t *buf, int len)
{
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(MDNS_PORT);
    dst.sin_addr.s_addr = inet_addr(MDNS_GROUP);
    return (int)sendto(fd, buf, (size_t)len, 0, (struct sockaddr *)&dst, sizeof(dst));
}

static void send_announcement(int fd, const char *hostname, const uint8_t ip[4], pose_t pose)
{
    int len = build_announcement(s_tx, MAX_DNS_BYTES, 0, hostname, ip, pose);
    if (len < 0) return;
    if (send_to_group(fd, s_tx, len) < 0) {
        ESP_LOGW(TAG, "mdns: announce send failed (%d)", errno);
        dump_alloc_failure("mdns announce");
    }
}

/* Returns fd >= 0, or negative error codes:
 *   -1 socket() failed, -2 bind failed, -3 multicast join failed. */
static int open_socket(const char *ip)
{
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (fd < 0) {
        ESP_LOGW(TAG, "mdns: socket failed (%d)", errno);
        return -1;
    }
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    int ttl = 255;
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    uint8_t loop = 1;
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(MDNS_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGW(TAG, "mdns: bind failed (%d)", errno);
        close(fd);
        return -2;
    }

    struct in_addr ifaddr;
    ifaddr.s_addr = inet_addr(ip);
    struct ip_mreq mreq;
    memset(&mreq, 0, sizeof(mreq));
    mreq.imr_multiaddr.s_addr = inet_addr(MDNS_GROUP);
    mreq.imr_interface.s_addr = ifaddr.s_addr;
    if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
        ESP_LOGW(TAG, "mdns: multicast join failed (%d); responder idle", errno);
        close(fd);
        return -3;
    }
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ifaddr, sizeof(ifaddr));
    return fd;
}

static bool read_link_state(bool *up, char *ip, size_t cap)
{
    taskENTER_CRITICAL(&s_state_mux);
    *up = s_link_up;
    strlcpy(ip, s_ip, cap);
    taskEXIT_CRITICAL(&s_state_mux);
    return *up;
}

static void sleep_ms(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
}

static void mdns_task(void *arg)
{
    (void)arg;
    pose_announcer_t announcer;
    memset(&announcer, 0, sizeof(announcer));
    uint32_t backoff_until = 0;
    bool have_backoff = false;

    while (1) {
        /* Beat unconditionally at the top of every outer iteration so all
         * wait states (link down, backoff, empty hostname) count as alive;
         * only a wedged loop stops the beat. */
        app_health_beat(APP_CH_MDNS);
        if (s_hostname[0] == '\0') {
            sleep_ms(1000);
            continue;
        }
        bool link = false;
        char ip_str[20];
        read_link_state(&link, ip_str, sizeof(ip_str));
        uint8_t ip[4];
        if (!link || !parse_ipv4(ip_str, ip)) {
            sleep_ms(200);
            continue;
        }
        uint32_t now = now_ms32();
        if (have_backoff && (int32_t)(now - backoff_until) < 0) {
            app_health_beat(APP_CH_MDNS);
            sleep_ms(200);
            continue;
        }
        have_backoff = false;

        int fd = open_socket(ip_str);
        if (fd < 0) {
            uint32_t wait_ms = (fd == -3) ? 60000u : 5000u;
            backoff_until = now_ms32() + wait_ms;
            have_backoff = true;
            app_health_beat(APP_CH_MDNS);
            continue;
        }

        ESP_LOGI(TAG,
                 "mdns: announcing %s.local at %s (service _stackchan._tcp port %u)",
                 s_hostname, ip_str, (unsigned)ADVERTISED_HTTP_PORT);

        pose_t initial = current_pose();
        send_announcement(fd, s_hostname, ip, initial);
        memset(&announcer, 0, sizeof(announcer));
        announcer_record(&announcer, initial, now_ms32());

        bool socket_ok = true;
        while (socket_ok) {
            app_health_beat(APP_CH_MDNS);
            read_link_state(&link, ip_str, sizeof(ip_str));
            if (!link) break;

            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(fd, &rfds);
            struct timeval tv;
            tv.tv_sec = 0;
            tv.tv_usec = (suseconds_t)(POSE_PUBLISH_MIN_INTERVAL_MS * 1000u);
            int r = select(fd + 1, &rfds, NULL, NULL, &tv);
            if (r < 0) {
                ESP_LOGW(TAG, "mdns: recv error (%d)", errno);
                socket_ok = false;
                break;
            }
            if (r > 0) {
                struct sockaddr_in peer;
                socklen_t plen = sizeof(peer);
                int n = (int)recvfrom(fd, s_rx, sizeof(s_rx), 0, (struct sockaddr *)&peer, &plen);
                if (n < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
                    ESP_LOGW(TAG, "mdns: recv error (%d)", errno);
                    socket_ok = false;
                    break;
                }
                if (n < 12) continue;
                query_kind_t kind = classify_query(s_rx, n, s_hostname);
                if (kind == QUERY_NONE) {
                    if (s_leader[0] != '\0') {
                        float pan = 0.0f;
                        float tilt = 0.0f;
                        if (parse_response_pose(s_rx, n, s_leader, &pan, &tilt)) {
                            app_core_look_at(pan, tilt, FOLLOWER_HOLD_MS);
                        }
                    }
                    continue;
                }
                uint16_t txid = be16(s_rx);
                pose_t pose = current_pose();
                int len = build_announcement(s_tx, MAX_DNS_BYTES, txid, s_hostname, ip, pose);
                if (len < 0) continue;
                if (send_to_group(fd, s_tx, len) < 0) {
                    ESP_LOGW(TAG, "mdns: send response to %s failed (%d)",
                             inet_ntoa(peer.sin_addr), errno);
                    dump_alloc_failure("mdns response");
                } else {
                    announcer_record(&announcer, pose, now_ms32());
                }
            } else {
                pose_t pose = current_pose();
                uint32_t t = now_ms32();
                if (!announcer_should_publish(&announcer, pose, t)) continue;
                send_announcement(fd, s_hostname, ip, pose);
                announcer_record(&announcer, pose, now_ms32());
            }
        }

        close(fd);
        /* Rust waits for the next link transition after serve_loop returns.
         * Poll for link-down, then let the outer loop re-announce on the
         * following up transition; a short backoff avoids hot-looping on a
         * persistent socket error. */
        sleep_ms(500);
    }
}

esp_err_t app_mdns_init(void)
{
    app_settings_t *cfg = (app_settings_t *)malloc(sizeof(app_settings_t));
    if (cfg != NULL && app_settings_get(cfg) == ESP_OK) {
        strlcpy(s_hostname, cfg->hostname, sizeof(s_hostname));
        strlcpy(s_leader, cfg->follower_leader_hostname, sizeof(s_leader));
    } else {
        strlcpy(s_hostname, "stackchan", sizeof(s_hostname));
        s_leader[0] = '\0';
    }
    free(cfg);

    if (s_leader[0] != '\0') {
        ESP_LOGI(TAG, "mdns-follower: tracking leader '%s' (hold %ums per update)", s_leader,
                 (unsigned)FOLLOWER_HOLD_MS);
    } else {
        ESP_LOGI(TAG, "mdns-follower: no leader configured, idle");
    }
    if (s_hostname[0] == '\0') {
        ESP_LOGI(TAG, "mdns: empty hostname configured — responder idle (task still beats)");
    }
    /* Register the process-wide alloc-failure hook (idempotent; only the
     * first registration is honored). This must happen after the heap is
     * up and before any streaming can start. */
    heap_caps_register_failed_alloc_callback(alloc_failed_hook);
    ESP_LOGI(TAG, "mdns: alloc-failure hook registered");

    /* Stack to PSRAM (fallback INTERNAL) so BLE's 56 KiB boot reserve holds:
     * mdns only opens sockets; no flash write. */
    if (xTaskCreatePinnedToCoreWithCaps(mdns_task, "app_mdns", 5120, NULL, 3, NULL,
                                        tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCoreWithCaps(mdns_task, "app_mdns", 5120, NULL, 3, NULL,
                                            tskNO_AFFINITY,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

void app_mdns_notify_link(bool up, const char *ip)
{
    taskENTER_CRITICAL(&s_state_mux);
    s_link_up = up;
    if (ip != NULL) {
        strlcpy(s_ip, ip, sizeof(s_ip));
    } else {
        s_ip[0] = '\0';
    }
    taskEXIT_CRITICAL(&s_state_mux);
}
