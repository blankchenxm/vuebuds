/*
 * hub #277: the link to the PC / phone as a USB CDC-NCM network adapter instead of CDC ACM
 * (nRF5340 DK build, prj_5340_ncm.conf). Same API as usb.c (usb.h), so main.c and central.c
 * are unchanged: the "port" is one TCP connection to 192.168.7.1:5000, "open" while connected.
 * The board is 192.168.7.1/24 and runs a DHCPv4 server (pool from .10), as fw_usbnet/ (hub #268).
 *
 * Sending: frames go into a ring buffer (callers: BT RX thread, main thread, work queue); a
 * sender thread moves it to the socket in large chunks, so one notification does not become
 * two small TCP segments. Receiving: the main thread reads the socket directly.
 *
 * Test page on port 80 (an iPhone has no tool for the TCP protocol): "/" is a page; its button
 * fetches /stream?s=<seconds>&a=<addr>,<addr> (12 hex digits each, MSB first). The bridge then
 * takes this HTTP connection as the PC: connects the boards, writes 0xB1 (stream) once both are
 * ready, sends the usual bridge frames as the response body for s seconds, then releases the
 * boards (like 'C' with none; no 0xBC) and closes. The page counts bytes and lost packets per slot.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/net/dhcpv4_server.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/socket.h>
#include <zephyr/usb/usbd.h>

#include <sample_usbd.h>

#include "central.h"
#include "usb.h"

#define BOARD_ADDR "192.168.7.1"
#define NETMASK    "255.255.255.0"
#define POOL_BASE  "192.168.7.10"
#define PORT       5000

RING_BUF_DECLARE(txRing, 16384);  // ring_buf limit is 32767 bytes here
static K_SEM_DEFINE(txData, 0, 1);
static K_SEM_DEFINE(txSpace, 0, 1);
static K_MUTEX_DEFINE(txLock);  // one frame at a time (BT RX thread and main thread both send)

static int listenFd = -1;
static volatile int clientFd = -1;
static atomic_t open;

static void closeClient(void)
{
  if (atomic_cas(&open, 1, 0)) {
    int fd = clientFd;
    clientFd = -1;
    zsock_close(fd);
    printk("[net] PC disconnected\n");
  }
}

static void dhcpThread(void *a, void *b, void *c)
{
  struct net_if *iface = net_if_get_default();
  struct in_addr base;
  zsock_inet_pton(AF_INET, POOL_BASE, &base);
  /* The interface comes up when the host selects the data alternate setting; retry. */
  for (int i = 0;; i++) {
    int err = net_dhcpv4_server_start(iface, &base);
    if (err == 0 || err == -EALREADY) {
      printk("[net] DHCPv4 server on, pool from %s\n", POOL_BASE);
      return;
    }
    if (i % 30 == 0) {
      printk("[net] DHCPv4 server not started yet (%d), retrying\n", err);
    }
    k_sleep(K_SECONDS(1));
  }
}
K_THREAD_DEFINE(dhcpTid, 2048, dhcpThread, NULL, NULL, NULL, 7, 0, 2000);

static void senderThread(void *a, void *b, void *c)
{
  for (;;) {
    k_sem_take(&txData, K_MSEC(100));
    for (;;) {
      uint8_t *p;
      uint32_t n = ring_buf_get_claim(&txRing, &p, 4096);
      if (n == 0) {
        ring_buf_get_finish(&txRing, 0);
        break;
      }
      int fd = clientFd;
      ssize_t sent = (atomic_get(&open) && fd >= 0) ? zsock_send(fd, p, n, 0) : -1;
      if (sent < 0) {
        ring_buf_get_finish(&txRing, n);  // no PC (or it went away): drop
        if (atomic_get(&open)) {
          printk("[net] send failed (%d)\n", errno);
          closeClient();
        }
      } else {
        ring_buf_get_finish(&txRing, sent);
      }
      k_sem_give(&txSpace);
    }
  }
}
K_THREAD_DEFINE(senderTid, 2048, senderThread, NULL, NULL, NULL, 6, 0, 0);

/* ---- test page (port 80) -------------------------------------------------------------- */

static const char page[] =
  "<!doctype html><html><head><meta name=viewport content='width=device-width'>"
  "<title>VueBuds bridge</title></head><body style='font-family:sans-serif'>"
  "<h3>VueBuds bridge (NCM)</h3>"
  "Seconds <input id=s value=30 size=4> <button onclick=go()>Stream both boards</button>"
  "<pre id=st></pre><pre id=o></pre><script>"
  "const A='E0A565DB66DF,EEB892D7D192';"
  "function log(t){o.textContent=t+'\\n'+o.textContent}"
  "async function go(){let s=+document.getElementById('s').value;let t=performance.now();"
  "let r;try{r=await fetch('/stream?s='+s+'&a='+A,{cache:'no-store'})}catch(e){log('fetch failed: '+e);return}"
  "if(!r.ok){log('bridge busy ('+r.status+')');return}"
  "let rd=r.body.getReader(),buf=new Uint8Array(0),by=[0,0],pk=[0,0],lo=[0,0],la=[-1,-1],t0=0,t1=0,shown=0;"
  "for(;;){let x=await rd.read();if(x.done)break;let v=x.value;"
  "let b=new Uint8Array(buf.length+v.length);b.set(buf);b.set(v,buf.length);buf=b;let i=0;"
  "while(buf.length-i>=6){if(buf[i]!=0xA5||buf[i+1]!=0x5A){i++;continue}"
  "let n=buf[i+4]|buf[i+5]<<8;if(buf.length-i<6+n)break;let ty=buf[i+2],sl=buf[i+3];"
  "if(ty==78&&sl<2&&n>0){let now=performance.now();if(!t0)t0=now;t1=now;by[sl]+=n;pk[sl]++;"
  "let q=buf[i+6];if(la[sl]>=0)lo[sl]+=(q-la[sl]-1)&255;la[sl]=q}i+=6+n}"
  "buf=buf.slice(i);let now=performance.now();if(t0&&now-shown>1000){shown=now;let d=(now-t0)/1000;"
  "st.textContent='slot 0: '+(by[0]/1024/d).toFixed(1)+' KB/s, slot 1: '+(by[1]/1024/d).toFixed(1)+' KB/s ('+d.toFixed(0)+' s)'}}"
  "let d=(t1-t0)/1000;log(new Date().toLocaleTimeString()+'  '+s+' s: slot 0 '+(by[0]/1024/d).toFixed(1)+' KB/s, slot 1 '"
  "+(by[1]/1024/d).toFixed(1)+' KB/s, total '+((by[0]+by[1])/1024/d).toFixed(1)+' KB/s; packets '+pk[0]+' / '+pk[1]"
  "+', lost '+lo[0]+' / '+lo[1])}"
  "</script></body></html>";

static void sendAll(int fd, const char *s, size_t n)
{
  while (n > 0) {
    ssize_t k = zsock_send(fd, s, n, 0);
    if (k <= 0) {
      return;
    }
    s += k;
    n -= k;
  }
}

static int parseAddrs(const char *q, bt_addr_le_t *addrs)
{
  int count = 0;
  const char *a = strstr(q, "a=");
  if (a == NULL) {
    return 0;
  }
  a += 2;
  while (count < CENTRAL_SLOTS) {
    uint8_t v[6];
    for (int i = 0; i < 6; i++) {
      char h[3] = {a[2 * i], a[2 * i + 1], 0};
      char *end;
      v[i] = (uint8_t)strtoul(h, &end, 16);
      if (end != h + 2) {
        return count;
      }
    }
    addrs[count].type = BT_ADDR_LE_RANDOM;
    for (int i = 0; i < 6; i++) {
      addrs[count].a.val[i] = v[5 - i];  // LSB first
    }
    count++;
    a += 12;
    if (*a != ',') {
      break;
    }
    a++;
  }
  return count;
}

static void streamRequest(int c, const char *req)
{
  bt_addr_le_t addrs[CENTRAL_SLOTS];
  const char *sp = strstr(req, "s=");
  int seconds = sp ? atoi(sp + 2) : 30;
  int n = parseAddrs(req, addrs);
  if (seconds <= 0 || seconds > 7200 || n == 0 || atomic_get(&open)) {
    static const char busy[] = "HTTP/1.1 409 Conflict\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
    sendAll(c, busy, sizeof(busy) - 1);
    zsock_close(c);
    return;
  }
  static const char hdr[] = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                            "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
  sendAll(c, hdr, sizeof(hdr) - 1);
  k_mutex_lock(&txLock, K_FOREVER);
  ring_buf_reset(&txRing);
  clientFd = c;
  atomic_set(&open, 1);
  k_mutex_unlock(&txLock);
  printk("[net] test page: stream %d s from %d board(s)\n", seconds, n);

  centralConfigure(addrs, n, 12);  // 15 ms, as the PC tools
  uint8_t mask = (1 << n) - 1;
  for (int i = 0; i < 300 && atomic_get(&open); i++) {  // up to 30 s for the links
    bool all = true;
    for (int s = 0; s < n; s++) {
      all = all && centralIsReady(s);
    }
    if (all) {
      break;
    }
    k_sleep(K_MSEC(100));
  }
  k_sleep(K_MSEC(500));  // as the PC tools: let MTU / PHY / data length settle
  static const uint8_t start = 0xB1;
  centralWrite(mask, &start, 1);
  for (int i = 0; i < seconds * 10 && atomic_get(&open); i++) {
    k_sleep(K_MSEC(100));
  }
  centralConfigure(NULL, 0, 0);  // release the boards (no 0xBC): they stop streaming on the disconnect
  k_sleep(K_MSEC(500));
  closeClient();
  printk("[net] test page: stream done\n");
}

static void httpThread(void *a, void *b, void *c)
{
  int lfd = -1;
  while (lfd < 0) {
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(80)};
    int s = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int one = 1;
    zsock_setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (s >= 0 && zsock_bind(s, (struct sockaddr *)&sa, sizeof(sa)) == 0 && zsock_listen(s, 2) == 0) {
      lfd = s;
    } else {
      if (s >= 0) {
        zsock_close(s);
      }
      k_sleep(K_SECONDS(1));
    }
  }
  for (;;) {
    int fd = zsock_accept(lfd, NULL, NULL);
    if (fd < 0) {
      k_sleep(K_MSEC(100));
      continue;
    }
    static char req[512];
    int got = 0;
    int64_t until = k_uptime_get() + 2000;
    while (got < (int)sizeof(req) - 1 && k_uptime_get() < until) {
      struct zsock_pollfd p = {.fd = fd, .events = ZSOCK_POLLIN};
      if (zsock_poll(&p, 1, 100) <= 0) {
        continue;
      }
      ssize_t k = zsock_recv(fd, req + got, sizeof(req) - 1 - got, 0);
      if (k <= 0) {
        break;
      }
      got += k;
      req[got] = 0;
      if (strstr(req, "\r\n\r\n")) {
        break;
      }
    }
    req[got] = 0;
    if (strncmp(req, "GET /stream", 11) == 0) {
      streamRequest(fd, req);  // closes fd
      continue;
    }
    char h[128];
    int hn = snprintf(h, sizeof(h), "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: %u\r\n"
                      "Cache-Control: no-store\r\nConnection: close\r\n\r\n", (unsigned)(sizeof(page) - 1));
    sendAll(fd, h, hn);
    sendAll(fd, page, sizeof(page) - 1);
    zsock_close(fd);
  }
}
K_THREAD_DEFINE(httpTid, 3072, httpThread, NULL, NULL, NULL, 7, 0, 3000);

bool usbInit(void)
{
  struct usbd_context *usbd = sample_usbd_init_device(NULL);
  if (usbd == NULL || usbd_enable(usbd) != 0) {
    return false;
  }
  struct net_if *iface = net_if_get_default();
  struct in_addr addr, mask;
  zsock_inet_pton(AF_INET, BOARD_ADDR, &addr);
  zsock_inet_pton(AF_INET, NETMASK, &mask);
  if (!net_if_ipv4_addr_add(iface, &addr, NET_ADDR_MANUAL, 0)) {
    return false;
  }
  net_if_ipv4_set_netmask_by_addr(iface, &addr, &mask);
  printk("[net] USB CDC-NCM on, %s/24, TCP port %u\n", BOARD_ADDR, PORT);
  return true;
}

bool usbHostOpen(void)
{
  return atomic_get(&open);
}

void usbWaitHostOpen(void)
{
  while (listenFd < 0) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(PORT)};
    int s = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int one = 1;
    zsock_setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (s >= 0 && zsock_bind(s, (struct sockaddr *)&a, sizeof(a)) == 0 && zsock_listen(s, 1) == 0) {
      listenFd = s;
    } else {
      printk("[net] listen failed (%d), retrying\n", errno);
      if (s >= 0) {
        zsock_close(s);
      }
      k_sleep(K_SECONDS(1));
    }
  }
  for (;;) {
    int c = zsock_accept(listenFd, NULL, NULL);
    if (c < 0) {
      k_sleep(K_MSEC(100));
      continue;
    }
    int one = 1;
    zsock_setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    k_mutex_lock(&txLock, K_FOREVER);
    ring_buf_reset(&txRing);  // nothing from an earlier session
    clientFd = c;
    atomic_set(&open, 1);
    k_mutex_unlock(&txLock);
    printk("[net] PC connected\n");
    return;
  }
}

bool usbReadTimeout(void *buf, uint32_t len, int32_t timeout_ms)
{
  uint8_t *dst = buf;
  int64_t deadline = k_uptime_get() + timeout_ms;
  while (len > 0) {
    int fd = clientFd;
    if (!atomic_get(&open) || fd < 0) {
      return false;
    }
    int wait = 100;
    if (timeout_ms >= 0) {
      int64_t left = deadline - k_uptime_get();
      if (left <= 0) {
        return false;
      }
      wait = left < 100 ? (int)left : 100;
    }
    struct zsock_pollfd p = {.fd = fd, .events = ZSOCK_POLLIN};
    int r = zsock_poll(&p, 1, wait);
    if (r <= 0) {
      continue;
    }
    ssize_t n = zsock_recv(fd, dst, len, 0);
    if (n <= 0) {
      closeClient();
      return false;
    }
    dst += n;
    len -= n;
  }
  return true;
}

void usbRead(void *buf, uint32_t len)
{
  usbReadTimeout(buf, len, -1);
}

static void writeLocked(const void *buf, uint32_t len)
{
  const uint8_t *src = buf;
  while (len > 0) {
    uint32_t n = ring_buf_put(&txRing, src, len);
    src += n;
    len -= n;
    k_sem_give(&txData);
    if (len > 0) {
      if (!atomic_get(&open)) {
        ring_buf_reset(&txRing);  // nobody reads: drop instead of blocking the BLE side forever
        return;
      }
      k_sem_take(&txSpace, K_MSEC(10));
    }
  }
}

void usbWrite(const void *buf, uint32_t len)
{
  k_mutex_lock(&txLock, K_FOREVER);
  writeLocked(buf, len);
  k_mutex_unlock(&txLock);
}

void usbSendFrame(uint8_t type, uint8_t slot, const void *payload, uint16_t len)
{
  uint8_t header[6] = {0xA5, 0x5A, type, slot, len & 0xFF, len >> 8};
  k_mutex_lock(&txLock, K_FOREVER);
  writeLocked(header, sizeof(header));
  writeLocked(payload, len);
  k_mutex_unlock(&txLock);
}
