/*
 * USB network-adapter experiment (hub #268). The DK enumerates as a USB Ethernet adapter
 * (CDC-ECM or CDC-NCM, chosen by the devicetree overlay) and serves, on 192.168.7.1:
 *   - DHCPv4 server handing out 192.168.7.10 and up (the host can also use link-local or a
 *     manual address in 192.168.7.0/24);
 *   - HTTP on port 80: "/" a page with a browser speed test (download /dl?kb=N, upload POST /ul),
 *     "/stat" plain-text counters;
 *   - TCP echo on 7, sink (discard) on 9, source (endless data) on 19, for nc / dd from a Mac.
 * One client at a time per port. No Bluetooth, no camera: this only answers "can a phone or a
 * computer talk to the bridge as a network adapter, and how fast".
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/dhcpv4_server.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/socket.h>
#include <zephyr/usb/usbd.h>

#include <sample_usbd.h>

LOG_MODULE_REGISTER(usbnet, LOG_LEVEL_INF);

#define BOARD_ADDR "192.168.7.1"
#define NETMASK    "255.255.255.0"
#define POOL_BASE  "192.168.7.10"

static uint8_t buf[4096];          /* shared by the source / download senders (read-only fill) */
static atomic_t stat_http, stat_dl_bytes, stat_ul_bytes, stat_echo_bytes, stat_sink_bytes,
	stat_src_bytes;

static int listen_on(uint16_t port)
{
	int s = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port)};
	int one = 1;

	if (s < 0) {
		LOG_ERR("socket %u: %d", port, errno);
		return -1;
	}
	zsock_setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (zsock_bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 || zsock_listen(s, 2) < 0) {
		LOG_ERR("bind/listen %u: %d", port, errno);
		zsock_close(s);
		return -1;
	}
	LOG_INF("listening on %u", port);
	return s;
}

static int send_all(int c, const void *p, size_t n)
{
	const uint8_t *b = p;

	while (n) {
		ssize_t k = zsock_send(c, b, n, 0);

		if (k <= 0) {
			return -1;
		}
		b += k;
		n -= k;
	}
	return 0;
}

/* ---- TCP echo / sink / source ------------------------------------------------------------ */

static void serve_simple(uint16_t port, int mode)
{
	int s;
	static uint8_t rx[3][1460];
	uint8_t *r = rx[mode];

	while ((s = listen_on(port)) < 0) {
		k_sleep(K_SECONDS(1));
	}
	for (;;) {
		int c = zsock_accept(s, NULL, NULL);
		int64_t t0 = k_uptime_get();
		long total = 0;

		if (c < 0) {
			continue;
		}
		for (;;) {
			ssize_t n;

			if (mode == 2) { /* source */
				if (send_all(c, buf, sizeof(buf)) < 0) {
					break;
				}
				total += sizeof(buf);
				atomic_add(&stat_src_bytes, sizeof(buf));
				continue;
			}
			n = zsock_recv(c, r, 1460, 0);
			if (n <= 0) {
				break;
			}
			total += n;
			if (mode == 0) { /* echo */
				atomic_add(&stat_echo_bytes, n);
				if (send_all(c, r, n) < 0) {
					break;
				}
			} else { /* sink */
				atomic_add(&stat_sink_bytes, n);
			}
		}
		zsock_close(c);
		int64_t ms = k_uptime_get() - t0;

		LOG_INF("port %u: %ld bytes in %lld ms (%ld KB/s)", port, total, ms,
			ms ? (long)(total / ms) : 0);
	}
}

static void echo_thread(void) { serve_simple(7, 0); }
static void sink_thread(void) { serve_simple(9, 1); }
static void source_thread(void) { serve_simple(19, 2); }

/* ---- HTTP -------------------------------------------------------------------------------- */

static const char page[] =
	"<!doctype html><html><head><meta charset=utf-8>"
	"<meta name=viewport content='width=device-width,initial-scale=1'>"
	"<title>vuebuds usbnet</title><style>body{font:16px -apple-system,sans-serif;margin:16px}"
	"button{font-size:16px;margin:4px 0;padding:8px 12px}pre{background:#eee;padding:8px}"
	"</style></head><body><h3>vuebuds usbnet test (hub #268)</h3>"
	"<p>Board 192.168.7.1, served over USB.</p>"
	"<button onclick=dl(256)>Download 256 KB</button> "
	"<button onclick=dl(1024)>Download 1 MB</button><br>"
	"<button onclick=ul(256)>Upload 256 KB</button> "
	"<button onclick=ul(1024)>Upload 1 MB</button><br>"
	"<button onclick=st()>Board counters</button>"
	"<pre id=o></pre><script>"
	"function log(s){o.textContent=s+'\\n'+o.textContent}"
	"async function dl(kb){let t=performance.now();let r=await fetch('/dl?kb='+kb+'&r='+t,"
	"{cache:'no-store'});let b=await r.arrayBuffer();let ms=performance.now()-t;"
	"log('download '+b.byteLength+' B in '+ms.toFixed(0)+' ms = '+(b.byteLength/ms).toFixed(1)"
	"+' KB/s')}"
	"async function ul(kb){let d=new Uint8Array(kb*1024);let t=performance.now();"
	"let r=await fetch('/ul',{method:'POST',body:d});let s=await r.text();"
	"let ms=performance.now()-t;log('upload '+d.length+' B in '+ms.toFixed(0)+' ms = '"
	"+(d.length/ms).toFixed(1)+' KB/s (board: '+s.trim()+')')}"
	"async function st(){let r=await fetch('/stat',{cache:'no-store'});log(await r.text())}"
	"</script></body></html>";

static void http_reply(int c, const char *type, const char *body, size_t len)
{
	char h[160];
	int n = snprintf(h, sizeof(h),
			 "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %u\r\n"
			 "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
			 type, (unsigned)len);

	if (send_all(c, h, n) == 0 && len) {
		send_all(c, body, len);
	}
}

static void http_one(int c)
{
	static char req[1024];
	size_t got = 0;
	char *end = NULL;

	/* Read the request line and headers (and maybe the start of a body). */
	while (got < sizeof(req) - 1) {
		ssize_t n = zsock_recv(c, req + got, sizeof(req) - 1 - got, 0);

		if (n <= 0) {
			return;
		}
		got += n;
		req[got] = 0;
		end = strstr(req, "\r\n\r\n");
		if (end) {
			break;
		}
	}
	if (!end) {
		return;
	}
	atomic_inc(&stat_http);

	if (strncmp(req, "GET /dl?kb=", 11) == 0) {
		long kb = strtol(req + 11, NULL, 10);
		long total;
		char h[160];
		int n;

		if (kb < 1) {
			kb = 1;
		}
		if (kb > 16384) {
			kb = 16384;
		}
		total = kb * 1024;
		n = snprintf(h, sizeof(h),
			     "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
			     "Content-Length: %ld\r\nCache-Control: no-store\r\n"
			     "Connection: close\r\n\r\n", total);
		if (send_all(c, h, n) < 0) {
			return;
		}
		while (total > 0) {
			size_t k = total > (long)sizeof(buf) ? sizeof(buf) : (size_t)total;

			if (send_all(c, buf, k) < 0) {
				return;
			}
			total -= k;
			atomic_add(&stat_dl_bytes, k);
		}
		return;
	}
	if (strncmp(req, "POST /ul", 8) == 0) {
		char *cl = strstr(req, "Content-Length:");
		long want = cl ? strtol(cl + 15, NULL, 10) : 0;
		long have = (long)(got - (size_t)(end + 4 - req));
		int64_t t0 = k_uptime_get();
		char out[64];
		static uint8_t rx[1460];

		while (have < want) {
			ssize_t n = zsock_recv(c, rx, sizeof(rx), 0);

			if (n <= 0) {
				break;
			}
			have += n;
		}
		atomic_add(&stat_ul_bytes, have);
		int64_t ms = k_uptime_get() - t0;
		int n = snprintf(out, sizeof(out), "%ld bytes, %lld ms after headers\n", have, ms);

		http_reply(c, "text/plain", out, n);
		return;
	}
	if (strncmp(req, "GET /stat", 9) == 0) {
		char out[256];
		int n = snprintf(out, sizeof(out),
				 "uptime %lld s\nhttp requests %ld\ndownload bytes %ld\n"
				 "upload bytes %ld\necho bytes %ld\nsink bytes %ld\nsource bytes %ld\n",
				 k_uptime_get() / 1000, (long)atomic_get(&stat_http),
				 (long)atomic_get(&stat_dl_bytes), (long)atomic_get(&stat_ul_bytes),
				 (long)atomic_get(&stat_echo_bytes), (long)atomic_get(&stat_sink_bytes),
				 (long)atomic_get(&stat_src_bytes));

		http_reply(c, "text/plain", out, n);
		return;
	}
	http_reply(c, "text/html", page, sizeof(page) - 1);
}

static void http_thread(void)
{
	int s;

	while ((s = listen_on(80)) < 0) {
		k_sleep(K_SECONDS(1));
	}
	for (;;) {
		int c = zsock_accept(s, NULL, NULL);

		if (c < 0) {
			continue;
		}
		http_one(c);
		zsock_close(c);
	}
}

K_THREAD_DEFINE(t_http, 4096, http_thread, NULL, NULL, NULL, 7, 0, 1000);
K_THREAD_DEFINE(t_echo, 2048, echo_thread, NULL, NULL, NULL, 7, 0, 1000);
K_THREAD_DEFINE(t_sink, 2048, sink_thread, NULL, NULL, NULL, 7, 0, 1000);
K_THREAD_DEFINE(t_src, 2048, source_thread, NULL, NULL, NULL, 7, 0, 1000);

/* ---- network + USB bring-up -------------------------------------------------------------- */

int main(void)
{
	struct usbd_context *usbd;
	struct net_if *iface = net_if_get_default();
	struct in_addr addr, mask, base;
	int err;

	memset(buf, 'x', sizeof(buf));

	usbd = sample_usbd_init_device(NULL);
	if (usbd == NULL) {
		LOG_ERR("USB device init failed");
		return 0;
	}
	err = usbd_enable(usbd);
	if (err) {
		LOG_ERR("usbd_enable: %d", err);
		return 0;
	}
	LOG_INF("USB enabled (%s)", IS_ENABLED(CONFIG_USBD_CDC_NCM_CLASS) ? "CDC-NCM" : "CDC-ECM");

	zsock_inet_pton(AF_INET, BOARD_ADDR, &addr);
	zsock_inet_pton(AF_INET, NETMASK, &mask);
	zsock_inet_pton(AF_INET, POOL_BASE, &base);
	if (!net_if_ipv4_addr_add(iface, &addr, NET_ADDR_MANUAL, 0)) {
		LOG_ERR("cannot set %s", BOARD_ADDR);
	}
	net_if_ipv4_set_netmask_by_addr(iface, &addr, &mask);
	LOG_INF("address %s/24", BOARD_ADDR);

	/* The interface comes up when the host selects the data alternate setting; retry. */
	for (int i = 0;; i++) {
		err = net_dhcpv4_server_start(iface, &base);
		if (err == 0 || err == -EALREADY) {
			LOG_INF("DHCPv4 server on, pool from %s", POOL_BASE);
			break;
		}
		if (i % 10 == 0) {
			LOG_INF("DHCPv4 server not started yet (%d), retrying", err);
		}
		k_sleep(K_SECONDS(1));
	}
	return 0;
}
