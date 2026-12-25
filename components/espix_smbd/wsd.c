/*
 * WS-Discovery, by which Windows finds what its Network folder shows; other
 * systems use mDNS (espix_net_announce()). A probe is multicast UDP, answered
 * with a name for this server, a UUID; a second one asks where that is; then
 * the client fetches what it is over HTTP. The messages are those of wsdd
 * (github.com/christgau/wsdd, MIT), which Windows, GNOME and KDE understand.
 *
 * It runs in smbd's loop: smbd_wsd_fds() before its select(), smbd_wsd_serve()
 * after it.
 */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/param.h>
#include <time.h>
#include <unistd.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "lwip/sockets.h"

#include "espix_kernel.h"
#include "espix_net.h"
#include "smbd_priv.h"

#define TAG "espix:smbd"

#define UDP_PORT   3702
#define HTTP_PORT  5357
#define GROUP      "239.255.255.250"
#define HTTP_US    2000000LL    /* for a request to arrive in */
#define IN_MAX     4096
#define OUT_MAX    3072

#define XMLSOAP    "http://schemas.xmlsoap.org/ws/"
#define NS_WSA     XMLSOAP "2004/08/addressing"
#define NS_WSD     XMLSOAP "2005/04/discovery"
#define NS_WSDP    XMLSOAP "2006/02/devprof"
#define TO_ALL     "urn:schemas-xmlsoap-org:ws:2005:04:discovery"
#define TO_CALLER  NS_WSA "/role/anonymous"

#define UUID_LEN   37

static struct wsd {
    int      udp, http, conn;
    char     uuid[UUID_LEN];
    char     host[32];
    char     last[96];                  /* the last message answered: each is sent several times */
    uint32_t started, sent;
    int64_t  conn_until;
    size_t   n;
    char     in[IN_MAX + 1];
    char     out[OUT_MAX];
} *s_wsd;

static esp_event_handler_instance_t s_ip_event;

static void uuid_new(char out[UUID_LEN])
{
    uint8_t b[16];
    esp_fill_random(b, sizeof(b));
    snprintf(out, UUID_LEN, "%02x%02x%02x%02x-%02x%02x-4%01x%02x-8%01x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2],
             b[3], b[4], b[5], b[6] & 15, b[7], b[8] & 15, b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

/* The text of the first element of this name, whatever its prefix. */
static bool element(const char *xml, const char *name, char *out, size_t len)
{
    const size_t n = strlen(name);
    for (const char *p = xml; (p = strstr(p, name)) != NULL; p += n) {
        if (p == xml || (p[-1] != ':' && p[-1] != '<') || (p[n] != '>' && !isspace((unsigned char)p[n]))) {
            continue;
        }
        const char *text = strchr(p, '>');
        if (text == NULL) {
            return false;
        }
        text++;
        text += strspn(text, " \t\r\n");
        const size_t size = strcspn(text, "< \t\r\n");
        if (size == 0 || size >= len) {
            return false;
        }
        memcpy(out, text, size);
        out[size] = '\0';
        return true;
    }
    return false;
}

static bool ends_with(const char *s, const char *end)
{
    const size_t n = strlen(s), m = strlen(end);
    return n >= m && strcmp(s + n - m, end) == 0;
}

/* One message in `out`; `answers` is the MessageID of what it answers, or NULL. 0 when it does not fit. */
static size_t message(struct wsd *w, char *out, size_t len, const char *action, const char *answers, const char *body)
{
    char id[UUID_LEN], seq[UUID_LEN];
    uuid_new(id);
    uuid_new(seq);
    const int n = snprintf(out, len,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<soap:Envelope xmlns:soap=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:wsa=\"" NS_WSA "\""
        " xmlns:wsd=\"" NS_WSD "\" xmlns:wsdp=\"" NS_WSDP "\" xmlns:wsx=\"" XMLSOAP "2004/09/mex\""
        " xmlns:pnpx=\"http://schemas.microsoft.com/windows/pnpx/2005/10\""
        " xmlns:pub=\"http://schemas.microsoft.com/windows/pub/2005/07\">"
        "<soap:Header><wsa:To>%s</wsa:To><wsa:Action>%s</wsa:Action><wsa:MessageID>urn:uuid:%s</wsa:MessageID>"
        "%s%s%s<wsd:AppSequence InstanceId=\"%u\" SequenceId=\"urn:uuid:%s\" MessageNumber=\"%u\"/></soap:Header>"
        "<soap:Body>%s</soap:Body></soap:Envelope>",
        (answers != NULL) ? TO_CALLER : TO_ALL, action, id, (answers != NULL) ? "<wsa:RelatesTo>" : "",
        (answers != NULL) ? answers : "", (answers != NULL) ? "</wsa:RelatesTo>" : "", (unsigned)w->started, seq,
        (unsigned)w->sent++, body);
    return (n > 0 && (size_t)n < len) ? (size_t)n : 0;
}

/* The answer to a request that reached this address, or 0 for none. */
static size_t answer(struct wsd *w, const char *in, const char *address, bool http)
{
    char action[96], id[sizeof(w->last)], types[96], body[1536];
    if (!element(in, "Action", action, sizeof(action)) || !element(in, "MessageID", id, sizeof(id))) {
        return 0;
    }
    if (http) {
        if (!ends_with(action, "/transfer/Get")) {
            return 0;
        }
        snprintf(body, sizeof(body),
            "<wsx:Metadata><wsx:MetadataSection Dialect=\"" NS_WSDP "/ThisDevice\"><wsdp:ThisDevice>"
            "<wsdp:FriendlyName>%s</wsdp:FriendlyName><wsdp:FirmwareVersion>1.0</wsdp:FirmwareVersion>"
            "<wsdp:SerialNumber>1</wsdp:SerialNumber></wsdp:ThisDevice></wsx:MetadataSection>"
            "<wsx:MetadataSection Dialect=\"" NS_WSDP "/ThisModel\"><wsdp:ThisModel>"
            "<wsdp:Manufacturer>espix</wsdp:Manufacturer><wsdp:ModelName>espix</wsdp:ModelName>"
            "<pnpx:DeviceCategory>Computers</pnpx:DeviceCategory></wsdp:ThisModel></wsx:MetadataSection>"
            "<wsx:MetadataSection Dialect=\"" NS_WSDP "/Relationship\"><wsdp:Relationship Type=\"" NS_WSDP "/host\">"
            "<wsdp:Host><wsa:EndpointReference><wsa:Address>urn:uuid:%s</wsa:Address></wsa:EndpointReference>"
            "<wsdp:Types>pub:Computer</wsdp:Types><wsdp:ServiceId>urn:uuid:%s</wsdp:ServiceId>"
            "<pub:Computer>%s/Workgroup:WORKGROUP</pub:Computer></wsdp:Host></wsdp:Relationship></wsx:MetadataSection>"
            "</wsx:Metadata>", w->host, w->uuid, w->uuid, w->host);
        return message(w, w->out, sizeof(w->out), XMLSOAP "2004/09/transfer/GetResponse", id, body);
    }

    const bool probe = ends_with(action, "/Probe");
    if ((!probe && !ends_with(action, "/Resolve")) || strcmp(id, w->last) == 0 ||
        (probe && element(in, "Types", types, sizeof(types)) && !ends_with(types, ":Device")) ||
        (!probe && strcasestr(in, w->uuid) == NULL)) {
        return 0;
    }
    strlcpy(w->last, id, sizeof(w->last));

    char where[96] = "";
    if (!probe) {
        snprintf(where, sizeof(where), "<wsd:XAddrs>http://%s:%d/%s</wsd:XAddrs>", address, HTTP_PORT, w->uuid);
    }
    const char *const what = probe ? "Probe" : "Resolve";
    snprintf(body, sizeof(body),
             "<wsd:%sMatches><wsd:%sMatch><wsa:EndpointReference><wsa:Address>urn:uuid:%s</wsa:Address>"
             "</wsa:EndpointReference><wsd:Types>wsdp:Device pub:Computer</wsd:Types>%s"
             "<wsd:MetadataVersion>1</wsd:MetadataVersion></wsd:%sMatch></wsd:%sMatches>",
             what, what, w->uuid, where, what, what);
    return message(w, w->out, sizeof(w->out), probe ? NS_WSD "/ProbeMatches" : NS_WSD "/ResolveMatches", id, body);
}

/* Hello or Bye, to every network there is an address on. */
static void tell_all(struct wsd *w, bool hello)
{
    char *const           out = heap_caps_malloc(OUT_MAX, MALLOC_CAP_SPIRAM);
    espix_ifinfo_t *const ifs = heap_caps_malloc(ESPIX_NET_IF_LIMIT * sizeof(*ifs), MALLOC_CAP_SPIRAM);
    const size_t          n   = (out != NULL && ifs != NULL) ? espix_net_iflist(ifs, ESPIX_NET_IF_LIMIT) : 0;
    for (size_t i = 0; i < n; i++) {
        if (!ifs[i].up || !ifs[i].has_addr || !ifs[i].has_mac) {
            continue;
        }
        const struct in_addr from = { .s_addr = ifs[i].ip };
        char address[INET_ADDRSTRLEN], body[384];
        inet_ntop(AF_INET, &from, address, sizeof(address));
        if (hello) {
            snprintf(body, sizeof(body),
                     "<wsd:Hello><wsa:EndpointReference><wsa:Address>urn:uuid:%s</wsa:Address></wsa:EndpointReference>"
                     "<wsd:XAddrs>http://%s:%d/%s</wsd:XAddrs><wsd:MetadataVersion>1</wsd:MetadataVersion></wsd:Hello>",
                     w->uuid, address, HTTP_PORT, w->uuid);
        } else {
            snprintf(body, sizeof(body), "<wsd:Bye><wsa:EndpointReference><wsa:Address>urn:uuid:%s</wsa:Address>"
                     "</wsa:EndpointReference></wsd:Bye>", w->uuid);
        }
        const struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(UDP_PORT),
                                        .sin_addr.s_addr = inet_addr(GROUP) };
        const size_t len = message(w, out, OUT_MAX, hello ? NS_WSD "/Hello" : NS_WSD "/Bye", NULL, body);
        (void)setsockopt(w->udp, IPPROTO_IP, IP_MULTICAST_IF, &from, sizeof(from));
        (void)sendto(w->udp, out, len, 0, (const struct sockaddr *)&to, sizeof(to));
    }
    free(ifs);
    free(out);
}

/* Join on the interfaces there are, all of them again when one has got an address. */
static void join(struct wsd *w)
{
    const struct ip_mreq all = { .imr_multiaddr.s_addr = inet_addr(GROUP), .imr_interface.s_addr = INADDR_ANY };
    (void)setsockopt(w->udp, IPPROTO_IP, IP_DROP_MEMBERSHIP, &all, sizeof(all));
    (void)setsockopt(w->udp, IPPROTO_IP, IP_ADD_MEMBERSHIP, &all, sizeof(all));
    tell_all(w, true);
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)base;
    (void)data;
    if (id == IP_EVENT_STA_GOT_IP || id == IP_EVENT_ETH_GOT_IP) {
        join(arg);
    }
}

static int listen_on(int type, uint16_t port)
{
    const int fd  = socket(AF_INET, type, 0);
    const int one = 1;
    const struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
    if (fd < 0) {
        return -1;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(fd, (const struct sockaddr *)&a, sizeof(a)) != 0 || (type == SOCK_STREAM && listen(fd, 2) != 0)) {
        close(fd);
        return -1;
    }
    return fd;
}

void smbd_wsd_start(const char *host)
{
    struct wsd *const w = heap_caps_calloc(1, sizeof(*w), MALLOC_CAP_SPIRAM);
    if (w == NULL) {
        return;
    }
    uint8_t mac[6] = { 0 };
    (void)esp_read_mac(mac, ESP_MAC_WIFI_STA);
    /* The same at every start, so that Windows knows the server again. */
    snprintf(w->uuid, sizeof(w->uuid), "65737069-7800-1000-8000-%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2],
             mac[3], mac[4], mac[5]);
    for (size_t i = 0; host[i] != '\0' && i + 1 < sizeof(w->host); i++) {
        w->host[i] = (char)toupper((unsigned char)host[i]);
    }
    w->started = (uint32_t)time(NULL);
    w->conn    = -1;
    w->udp     = listen_on(SOCK_DGRAM, UDP_PORT);
    w->http    = listen_on(SOCK_STREAM, HTTP_PORT);
    s_wsd      = w;
    if (w->udp < 0 || w->http < 0) {
        espix_klog(ESPIX_KLOG_WARN, TAG, "no WS-Discovery: Windows will not list this server");
        smbd_wsd_stop();
        return;
    }
    join(w);
    (void)esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID, on_ip_event, w, &s_ip_event);
}

static void conn_end(struct wsd *w)
{
    if (w->conn >= 0) {
        close(w->conn);
        w->conn = -1;
    }
}

void smbd_wsd_stop(void)
{
    struct wsd *const w = s_wsd;
    s_wsd = NULL;
    if (w == NULL) {
        return;
    }
    if (s_ip_event != NULL) {
        (void)esp_event_handler_instance_unregister(IP_EVENT, ESP_EVENT_ANY_ID, s_ip_event);
        s_ip_event = NULL;
        tell_all(w, false);
    }
    conn_end(w);
    if (w->udp >= 0) {
        close(w->udp);
    }
    if (w->http >= 0) {
        close(w->http);
    }
    free(w);
}

bool smbd_wsd_fds(fd_set *rfds, int *maxfd)
{
    struct wsd *const w = s_wsd;
    if (w == NULL) {
        return false;
    }
    const int fds[] = { w->udp, (w->conn >= 0) ? w->conn : w->http };       /* one client at a time */
    for (size_t i = 0; i < sizeof(fds) / sizeof(fds[0]); i++) {
        FD_SET(fds[i], rfds);
        *maxfd = MAX(*maxfd, fds[i]);
    }
    return w->conn >= 0;
}

/* The address to give a peer, the default route's if several would do; false for one on none of our networks. */
static bool address_for(uint32_t peer, char address[INET_ADDRSTRLEN])
{
    espix_ifinfo_t *const ifs = heap_caps_malloc(ESPIX_NET_IF_LIMIT * sizeof(*ifs), MALLOC_CAP_SPIRAM);
    const size_t          n   = (ifs != NULL) ? espix_net_iflist(ifs, ESPIX_NET_IF_LIMIT) : 0;
    char route[ESPIX_IF_NAME_MAX] = "";
    bool found = false;
    (void)espix_net_default_route(route, sizeof(route), NULL);
    for (size_t i = 0; i < n; i++) {
        if (ifs[i].up && ifs[i].has_addr && ((ifs[i].ip ^ peer) & ifs[i].netmask) == 0 &&
            (!found || strcmp(ifs[i].name, route) == 0)) {
            inet_ntop(AF_INET, &ifs[i].ip, address, INET_ADDRSTRLEN);
            found = true;
        }
    }
    free(ifs);
    return found;
}

static void serve_udp(struct wsd *w)
{
    struct sockaddr_in from;
    socklen_t          from_len = sizeof(from);
    char               address[INET_ADDRSTRLEN], *const in = w->in;
    conn_end(w);                        /* a request that is only half here loses its buffer */
    const ssize_t got = recvfrom(w->udp, in, IN_MAX, MSG_DONTWAIT, (struct sockaddr *)&from, &from_len);
    if (got <= 0) {
        return;
    }
    in[got] = '\0';
    if (address_for(from.sin_addr.s_addr, address)) {
        const size_t len = answer(w, in, address, false);
        if (len > 0) {
            (void)sendto(w->udp, w->out, len, 0, (const struct sockaddr *)&from, from_len);
        }
    }
}

static void serve_http(struct wsd *w)
{
    const ssize_t got = recv(w->conn, w->in + w->n, IN_MAX - w->n, MSG_DONTWAIT);
    if (got <= 0) {
        conn_end(w);
        return;
    }
    w->n += (size_t)got;
    w->in[w->n] = '\0';

    const char *const body   = strstr(w->in, "\r\n\r\n");
    const char *const length = strcasestr(w->in, "\r\nContent-Length:");
    if (body == NULL || (length != NULL && length < body &&
                         strlen(body + 4) < strtoul(length + strlen("\r\nContent-Length:"), NULL, 10))) {
        if (w->n == IN_MAX) {
            conn_end(w);
        }
        return;                         /* there is more to come */
    }
    const size_t len = answer(w, body, NULL, true);
    char         head[128];
    const int    n = snprintf(head, sizeof(head), "HTTP/1.1 %s\r\nContent-Type: application/soap+xml\r\n"
                              "Content-Length: %u\r\nConnection: close\r\n\r\n",
                              (len > 0) ? "200 OK" : "400 Bad Request", (unsigned)len);
    (void)send(w->conn, head, (size_t)n, MSG_DONTWAIT);
    (void)send(w->conn, w->out, len, MSG_DONTWAIT);
    conn_end(w);
}

void smbd_wsd_serve(const fd_set *rfds)
{
    struct wsd *const w = s_wsd;
    if (w == NULL) {
        return;
    }
    if (w->conn >= 0) {
        if (FD_ISSET(w->conn, rfds)) {
            serve_http(w);
        } else if (esp_timer_get_time() > w->conn_until) {
            conn_end(w);
        }
    } else if (FD_ISSET(w->http, rfds)) {
        w->conn       = accept(w->http, NULL, NULL);
        w->conn_until = esp_timer_get_time() + HTTP_US;
        w->n          = 0;
    }
    if (FD_ISSET(w->udp, rfds)) {
        serve_udp(w);
    }
}
