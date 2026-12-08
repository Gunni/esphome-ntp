// LD_PRELOAD shim between an ESPHome host build and clknetsim.so (tests/clknetsim/run.py loads it first:
// LD_PRELOAD=shim.so:clknetsim.so). clknetsim fakes the socket and clock calls of programs that wait in
// select() for their sockets (chronyd, ntpd). Our host transports poll non-blocking sockets from ESPHome's
// main loop instead and take the kernel's receive timestamp, so three things don't fit:
//
//  - socket(): clknetsim refuses SOCK_NONBLOCK / SOCK_CLOEXEC in the type. They are dropped here; a clknetsim
//    socket never blocks in recvmsg anyway (no packet: EWOULDBLOCK).
//  - select(): ESPHome's loop sleeps in select() without our sockets, and clknetsim then queues a packet until
//    the sleep is over, up to a loop interval (16 ms) late; a real kernel stamps it on arrival. Here the UDP
//    sockets opened through this shim are added to every select(), so the sleep ends when a packet arrives.
//    The caller is told "1 ready" with none of the caller's descriptors set: ESPHome's wakeable_delay() takes that
//    as an application socket with data and runs the component phase at once (after a plain early return it
//    would wait out the loop interval first), so the transport polls the socket at the arrival time.
//  - recvmsg(): clknetsim hands out "the next packet of this node" and asserts that it is for the socket
//    asked. A socket is therefore only read when select() reported a packet for it, and the packet gets an
//    SCM_TIMESTAMPNS stamp (the simulated clock now, which is the arrival time) when SO_TIMESTAMPNS was set.
//  - connect(): ESPHome's loop has a wake-up socket for other threads, a UDP socket connected to itself over
//    127.0.0.1. clknetsim has no loopback to connect to (it asserts); the call is answered here and the socket
//    stays unused, as nothing in these builds wakes the loop from another thread.
//  - adjtime(): clknetsim starts a slew at the next full second of simulated time and spreads it over the
//    second after that (its README, Limitations), where a kernel (Linux at 500 ppm, ESP-IDF's newlib at
//    1/64) starts at once. The client's 1 Hz follower states the system clock's whole error on every tick; with
//    up to two seconds until a slew has taken effect that loop rings (+-100 ppm seen), which no device does.
//    Here a slew starts at the call: it is spread over one second as clknetsim does, at 500 ppm at most
//    (Linux's rate; what is left goes into the next second), as a frequency offset through clknetsim's
//    adjtimex(), which takes effect immediately. settimeofday() cancels it, as in a kernel.
//
// Nothing of clknetsim is changed; it is built unpatched from the pinned commit.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/timex.h>
#include <time.h>
#include <unistd.h>

#define MAX_FD 1024

static unsigned char tracked[MAX_FD];  // a simulated UDP socket opened through socket() below
static unsigned char pending[MAX_FD];  // select() reported a packet for it that has not been read yet
static unsigned char stamps[MAX_FD];   // SO_TIMESTAMPNS is on
static int max_fd = -1;

static int (*next_socket)(int, int, int);
static int (*next_close)(int);
static int (*next_connect)(int, const struct sockaddr *, socklen_t);
static int (*next_select)(int, fd_set *, fd_set *, fd_set *, struct timeval *);
static ssize_t (*next_recvmsg)(int, struct msghdr *, int);
static int (*next_setsockopt)(int, int, int, const void *, socklen_t);

static int (*next_settimeofday)(const struct timeval *, const struct timezone *);

static void resolve(void) {
  if (next_socket != NULL)
    return;
  next_socket = dlsym(RTLD_NEXT, "socket");
  next_close = dlsym(RTLD_NEXT, "close");
  next_connect = dlsym(RTLD_NEXT, "connect");
  next_select = dlsym(RTLD_NEXT, "select");
  next_recvmsg = dlsym(RTLD_NEXT, "recvmsg");
  next_setsockopt = dlsym(RTLD_NEXT, "setsockopt");
  next_settimeofday = dlsym(RTLD_NEXT, "settimeofday");
}

// --- adjtime as a slew that starts now ---

#define MAX_SLEW_US 500.0  // per second

static double slew_left_us;  // not yet handed to adjtimex
static double slew_now_us;   // being slewed in the current second
static double slew_end_s;    // when the current second is over (raw monotonic clock)
static int slewing;

static double raw_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
  return (double) ts.tv_sec + (double) ts.tv_nsec / 1e9;
}

static void set_slew_ppm(double ppm) {
  struct timex tx;
  memset(&tx, 0, sizeof(tx));
  tx.modes = ADJ_FREQUENCY;
  tx.freq = (long) (ppm * 65536.0);
  adjtimex(&tx);
}

// Hand the next second's share of the slew to the clock, or stop.
static void slew_next(void) {
  double chunk = slew_left_us;
  if (chunk > MAX_SLEW_US)
    chunk = MAX_SLEW_US;
  if (chunk < -MAX_SLEW_US)
    chunk = -MAX_SLEW_US;
  slew_left_us -= chunk;
  slew_now_us = chunk;
  slew_end_s = raw_s() + 1.0;
  if (chunk != 0.0 || slewing)
    set_slew_ppm(chunk);
  slewing = chunk != 0.0;
}

static double slew_remaining_us(void) {
  double rest = slewing ? slew_now_us * (slew_end_s - raw_s()) : 0.0;
  return slew_left_us + rest;
}

int adjtime(const struct timeval *delta, struct timeval *olddelta) {
  if (olddelta != NULL) {
    long long us = (long long) slew_remaining_us();
    olddelta->tv_sec = us / 1000000;
    olddelta->tv_usec = us % 1000000;
  }
  if (delta != NULL) {
    slew_left_us = (double) delta->tv_sec * 1e6 + (double) delta->tv_usec;
    slew_next();
  }
  return 0;
}

int settimeofday(const struct timeval *tv, const struct timezone *tz) {
  resolve();
  slew_left_us = 0.0;
  if (slewing)
    slew_next();
  return next_settimeofday(tv, tz);
}

// --- sockets ---

int socket(int domain, int type, int protocol) {
  resolve();
  int fd = next_socket(domain, type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC), protocol);
  if (fd >= 0 && fd < MAX_FD && (domain == AF_INET || domain == AF_INET6) &&
      (type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) == SOCK_DGRAM) {
    tracked[fd] = 1;
    pending[fd] = 0;
    stamps[fd] = 0;
    if (fd > max_fd)
      max_fd = fd;
  }
  return fd;
}

int close(int fd) {
  resolve();
  if (fd >= 0 && fd < MAX_FD)
    tracked[fd] = pending[fd] = stamps[fd] = 0;
  return next_close(fd);
}

int connect(int fd, const struct sockaddr *addr, socklen_t len) {
  resolve();
  if (fd >= 0 && fd < MAX_FD && tracked[fd] && addr != NULL && addr->sa_family == AF_INET &&
      len >= sizeof(struct sockaddr_in) &&
      ((const struct sockaddr_in *) addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK)) {
    tracked[fd] = 0;
    return 0;
  }
  return next_connect(fd, addr, len);
}

int setsockopt(int fd, int level, int optname, const void *optval, socklen_t optlen) {
  resolve();
  if (fd >= 0 && fd < MAX_FD && tracked[fd] && level == SOL_SOCKET && optname == SO_TIMESTAMPNS &&
      optlen >= sizeof(int))
    stamps[fd] = *(const int *) optval != 0;
  return next_setsockopt(fd, level, optname, optval, optlen);
}

int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timeval *timeout) {
  resolve();
  if (slewing && raw_s() >= slew_end_s)
    slew_next();
  fd_set all;
  FD_ZERO(&all);
  if (readfds != NULL) {
    for (int fd = 0; fd < nfds && fd < MAX_FD; fd++) {
      if (FD_ISSET(fd, readfds))
        FD_SET(fd, &all);
    }
  }
  int n = nfds;
  for (int fd = 0; fd <= max_fd; fd++) {
    if (!tracked[fd])
      continue;
    if (pending[fd] && (readfds == NULL || fd >= nfds || !FD_ISSET(fd, readfds))) {
      // Not read yet: the caller polls it next. clknetsim would report the same packet again at once.
      if (readfds != NULL)
        FD_ZERO(readfds);
      if (writefds != NULL)
        FD_ZERO(writefds);
      if (exceptfds != NULL)
        FD_ZERO(exceptfds);
      return 1;
    }
    FD_SET(fd, &all);
    if (fd >= n)
      n = fd + 1;
  }
  fd_set asked;
  FD_ZERO(&asked);
  if (readfds != NULL)
    asked = *readfds;
  int r = next_select(n, &all, writefds, exceptfds, timeout);
  if (readfds != NULL)
    FD_ZERO(readfds);
  if (r <= 0)
    return r;
  int ready = 0;
  for (int fd = 0; fd < n && fd < MAX_FD; fd++) {
    if (!FD_ISSET(fd, &all))
      continue;
    if (readfds != NULL && fd < nfds && FD_ISSET(fd, &asked)) {
      FD_SET(fd, readfds);
      ready++;
    } else if (tracked[fd]) {
      pending[fd] = 1;
      ready++;
    }
  }
  return ready;
}

ssize_t recvmsg(int fd, struct msghdr *msg, int flags) {
  resolve();
  if (fd < 0 || fd >= MAX_FD || !tracked[fd])
    return next_recvmsg(fd, msg, flags);
  if (!pending[fd]) {
    errno = EWOULDBLOCK;
    return -1;
  }
  pending[fd] = 0;
  void *control = msg->msg_control;
  size_t control_len = msg->msg_controllen;
  ssize_t r = next_recvmsg(fd, msg, flags & ~MSG_TRUNC);
  if (r >= 0 && stamps[fd] && control != NULL && msg->msg_controllen == 0 &&
      control_len >= CMSG_SPACE(sizeof(struct timespec))) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    struct cmsghdr *c = control;
    memset(c, 0, CMSG_SPACE(sizeof(now)));
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_TIMESTAMPNS;
    c->cmsg_len = CMSG_LEN(sizeof(now));
    memcpy(CMSG_DATA(c), &now, sizeof(now));
    msg->msg_controllen = CMSG_SPACE(sizeof(now));
  }
  return r;
}
