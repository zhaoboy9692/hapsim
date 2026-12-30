#include "ohos_internal.h"

#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <os/os_sync_wait_on_address.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* Linux ARM64 标志常量 */
#define L_O_NONBLOCK 04000
#define L_O_CLOEXEC 02000000
#define L_EFD_SEMAPHORE 1

#define L_EPOLLIN 0x001u
#define L_EPOLLPRI 0x002u
#define L_EPOLLOUT 0x004u
#define L_EPOLLERR 0x008u
#define L_EPOLLHUP 0x010u
#define L_EPOLLRDHUP 0x2000u
#define L_EPOLLONESHOT (1u << 30)
#define L_EPOLLET (1u << 31)
#define L_EPOLL_CLOEXEC L_O_CLOEXEC

static int apply_fd_flags(int fd, int lflags) {
  if ((lflags & L_O_NONBLOCK) && fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) < 0) return -1;
  if ((lflags & L_O_CLOEXEC) && fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return -1;
  return 0;
}

/* --------------------------------------------------------------------------
 * pipe2
 * -------------------------------------------------------------------------- */
static int s_pipe2(int fds[2], int flags) {
  if (flags & ~(L_O_NONBLOCK | L_O_CLOEXEC)) {
    ohos_set_errno(EINVAL);
    return -1;
  }
  int p[2];
  if (pipe(p) != 0) {
    ohos_set_errno(errno);
    return -1;
  }
  if (apply_fd_flags(p[0], flags) || apply_fd_flags(p[1], flags)) {
    int e = errno;
    close(p[0]);
    close(p[1]);
    ohos_set_errno(e);
    return -1;
  }
  fds[0] = p[0];
  fds[1] = p[1];
  return 0;
}

/* --------------------------------------------------------------------------
 * eventfd (socketpair 驱动，兼容 poll / epoll / edge-triggered / semaphore)
 * -------------------------------------------------------------------------- */
#define MAX_EFD_FDS 65536

typedef struct OhosEventFd {
  int rd, wr;
  int semaphore;
  int waiters;
  int dead;
  uint64_t count;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  struct OhosEventFd *next;
} OhosEventFd;

static unsigned char g_efd_mark[MAX_EFD_FDS];
static OhosEventFd *g_efds = NULL;
static pthread_mutex_t g_efd_mu = PTHREAD_MUTEX_INITIALIZER;

static int s_eventfd(unsigned initval, int flags) {
  if (flags & ~(L_EFD_SEMAPHORE | L_O_NONBLOCK | L_O_CLOEXEC)) {
    ohos_set_errno(EINVAL);
    return -1;
  }
  int p[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, p) != 0) {
    ohos_set_errno(errno);
    return -1;
  }
  if (p[0] >= MAX_EFD_FDS || apply_fd_flags(p[0], flags) || fcntl(p[1], F_SETFD, FD_CLOEXEC) < 0) {
    int e = p[0] >= MAX_EFD_FDS ? EMFILE : errno;
    close(p[0]);
    close(p[1]);
    ohos_set_errno(e);
    return -1;
  }
  OhosEventFd *e = calloc(1, sizeof *e);
  if (!e) {
    close(p[0]);
    close(p[1]);
    ohos_set_errno(ENOMEM);
    return -1;
  }
  e->rd = p[0];
  e->wr = p[1];
  e->semaphore = (flags & L_EFD_SEMAPHORE) != 0;
  e->count = initval;
  pthread_mutex_init(&e->mu, NULL);
  pthread_cond_init(&e->cv, NULL);
  if (initval) {
    char b = 1;
    (void)send(e->wr, &b, 1, MSG_DONTWAIT);
  }
  pthread_mutex_lock(&g_efd_mu);
  e->next = g_efds;
  g_efds = e;
  g_efd_mark[e->rd] = 1;
  pthread_mutex_unlock(&g_efd_mu);
  return e->rd;
}

static OhosEventFd *efd_acquire(int fd) {
  if ((unsigned)fd >= MAX_EFD_FDS || !g_efd_mark[fd]) return NULL;
  pthread_mutex_lock(&g_efd_mu);
  OhosEventFd *e = g_efds;
  while (e && e->rd != fd) e = e->next;
  if (e) {
    pthread_mutex_lock(&e->mu);
    e->waiters++;
  }
  pthread_mutex_unlock(&g_efd_mu);
  return e;
}

static void efd_release(OhosEventFd *e) {
  int destroy = (--e->waiters == 0 && e->dead);
  pthread_mutex_unlock(&e->mu);
  if (destroy) {
    pthread_mutex_destroy(&e->mu);
    pthread_cond_destroy(&e->cv);
    free(e);
  }
}

static int fd_is_nonblock(int fd) { return (fcntl(fd, F_GETFL) & O_NONBLOCK) != 0; }

static ssize_t efd_read_locked(OhosEventFd *e, void *buf, size_t n) {
  if (n < 8) {
    efd_release(e);
    ohos_set_errno(EINVAL);
    return -1;
  }
  while (!e->count) {
    if (e->dead) {
      efd_release(e);
      ohos_set_errno(EBADF);
      return -1;
    }
    if (fd_is_nonblock(e->rd)) {
      efd_release(e);
      ohos_set_errno(EAGAIN);
      return -1;
    }
    pthread_cond_wait(&e->cv, &e->mu);
  }
  uint64_t val = e->semaphore ? 1 : e->count;
  e->count -= val;
  if (!e->count) {
    char drain[256];
    while (recv(e->rd, drain, sizeof drain, MSG_DONTWAIT) > 0) {
    }
  }
  pthread_cond_broadcast(&e->cv);
  efd_release(e);
  memcpy(buf, &val, 8);
  return 8;
}

static ssize_t efd_write_locked(OhosEventFd *e, const void *buf, size_t n) {
  if (n < 8) {
    efd_release(e);
    ohos_set_errno(EINVAL);
    return -1;
  }
  uint64_t v = 0;
  memcpy(&v, buf, 8);
  if (v == UINT64_MAX) {
    efd_release(e);
    ohos_set_errno(EINVAL);
    return -1;
  }
  while (UINT64_MAX - 1 - e->count < v) {
    if (e->dead) {
      efd_release(e);
      ohos_set_errno(EBADF);
      return -1;
    }
    if (fd_is_nonblock(e->rd)) {
      efd_release(e);
      ohos_set_errno(EAGAIN);
      return -1;
    }
    pthread_cond_wait(&e->cv, &e->mu);
  }
  if (v) {
    char b = 1;
    (void)send(e->wr, &b, 1, MSG_DONTWAIT);
    e->count += v;
    pthread_cond_broadcast(&e->cv);
  }
  efd_release(e);
  return 8;
}

static void efd_on_close(int fd) {
  if ((unsigned)fd >= MAX_EFD_FDS || !g_efd_mark[fd]) return;
  pthread_mutex_lock(&g_efd_mu);
  OhosEventFd **pp = &g_efds, *e = NULL;
  while (*pp && (*pp)->rd != fd) pp = &(*pp)->next;
  if (*pp) {
    e = *pp;
    *pp = e->next;
    g_efd_mark[fd] = 0;
    pthread_mutex_lock(&e->mu);
    e->waiters++;
  }
  pthread_mutex_unlock(&g_efd_mu);
  if (!e) return;
  close(e->wr);
  e->dead = 1;
  pthread_cond_broadcast(&e->cv);
  efd_release(e);
}

static int s_eventfd_read(int fd, uint64_t *val) {
  return ohos_events_read(fd, val, sizeof *val) == (ssize_t)sizeof *val ? 0 : -1;
}

static int s_eventfd_write(int fd, uint64_t val) {
  return ohos_events_write(fd, &val, sizeof val) == (ssize_t)sizeof val ? 0 : -1;
}

/* --------------------------------------------------------------------------
 * timerfd (GCD dispatch_source_t + socketpair 驱动，完美兼容 epoll / poll / read / close)
 * -------------------------------------------------------------------------- */
typedef struct {
  struct timespec it_interval;
  struct timespec it_value;
} LinuxItimerspec;

typedef struct OhosTimerFd {
  int rd, wr;
  int clockid;
  int dead;
  int waiters;
  uint64_t expirations;
  uint64_t interval_ns;
  uint64_t next_fire_ns; /* CLOCK_MONOTONIC ns, 0 表示未启动 */
  dispatch_source_t timer;
  pthread_mutex_t mu;
  pthread_cond_t cv;
  struct OhosTimerFd *next;
} OhosTimerFd;

static unsigned char g_tfd_mark[MAX_EFD_FDS];
static OhosTimerFd *g_tfds = NULL;
static pthread_mutex_t g_tfd_mu = PTHREAD_MUTEX_INITIALIZER;

static uint64_t tfd_now_ns(int clockid) {
  struct timespec ts;
  clock_gettime(clockid == 0 ? CLOCK_REALTIME : CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static OhosTimerFd *tfd_acquire(int fd) {
  if ((unsigned)fd >= MAX_EFD_FDS || !g_tfd_mark[fd]) return NULL;
  pthread_mutex_lock(&g_tfd_mu);
  OhosTimerFd *t = g_tfds;
  while (t && t->rd != fd) t = t->next;
  if (t) {
    pthread_mutex_lock(&t->mu);
    t->waiters++;
  }
  pthread_mutex_unlock(&g_tfd_mu);
  return t;
}

static void tfd_release(OhosTimerFd *t) {
  int destroy = (--t->waiters == 0 && t->dead);
  pthread_mutex_unlock(&t->mu);
  if (destroy) {
    pthread_mutex_destroy(&t->mu);
    pthread_cond_destroy(&t->cv);
    free(t);
  }
}

static void tfd_cancel_timer_locked(OhosTimerFd *t) {
  if (t->timer) {
    dispatch_source_t old = t->timer;
    t->timer = NULL;
    dispatch_source_cancel(old);
    dispatch_release(old);
  }
}

static int s_timerfd_create(int clockid, int flags) {
  if (clockid != 0 /* REALTIME */ && clockid != 1 /* MONOTONIC */ &&
      clockid != 7 /* BOOTTIME */ && clockid != 8 && clockid != 9) {
    ohos_set_errno(EINVAL);
    return -1;
  }
  if (flags & ~(L_O_NONBLOCK | L_O_CLOEXEC)) {
    ohos_set_errno(EINVAL);
    return -1;
  }
  int p[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, p) != 0) {
    ohos_set_errno(errno);
    return -1;
  }
  if (p[0] >= MAX_EFD_FDS || apply_fd_flags(p[0], flags) || fcntl(p[1], F_SETFD, FD_CLOEXEC) < 0) {
    int e = p[0] >= MAX_EFD_FDS ? EMFILE : errno;
    close(p[0]);
    close(p[1]);
    ohos_set_errno(e);
    return -1;
  }
  OhosTimerFd *t = calloc(1, sizeof *t);
  if (!t) {
    close(p[0]);
    close(p[1]);
    ohos_set_errno(ENOMEM);
    return -1;
  }
  t->rd = p[0];
  t->wr = p[1];
  t->clockid = clockid;
  pthread_mutex_init(&t->mu, NULL);
  pthread_cond_init(&t->cv, NULL);
  pthread_mutex_lock(&g_tfd_mu);
  t->next = g_tfds;
  g_tfds = t;
  g_tfd_mark[t->rd] = 1;
  pthread_mutex_unlock(&g_tfd_mu);
  return t->rd;
}

static void tfd_fill_remaining_locked(OhosTimerFd *t, LinuxItimerspec *out) {
  memset(out, 0, sizeof *out);
  out->it_interval.tv_sec = (time_t)(t->interval_ns / 1000000000ULL);
  out->it_interval.tv_nsec = (long)(t->interval_ns % 1000000000ULL);
  if (t->next_fire_ns) {
    uint64_t now = tfd_now_ns(1);
    uint64_t rem = t->next_fire_ns > now ? (t->next_fire_ns - now) : 1;
    out->it_value.tv_sec = (time_t)(rem / 1000000000ULL);
    out->it_value.tv_nsec = (long)(rem % 1000000000ULL);
  }
}

static int s_timerfd_gettime(int fd, LinuxItimerspec *cur_val) {
  if (!cur_val) { ohos_set_errno(EFAULT); return -1; }
  OhosTimerFd *t = tfd_acquire(fd);
  if (!t) { ohos_set_errno(EINVAL); return -1; }
  tfd_fill_remaining_locked(t, cur_val);
  tfd_release(t);
  return 0;
}

static uint64_t tfd_timespec_to_ns_clamped(const struct timespec *ts) {
  /* 防止 Flutter TimePoint::Max() 传入极大 tv_sec 造成 64 位乘法溢出回绕 */
  static const int64_t kMaxSec = 3153600000LL; /* 100 年 (~3.15e18 ns < INT64_MAX/2) */
  if (ts->tv_sec >= kMaxSec) return (uint64_t)kMaxSec * 1000000000ULL;
  return (uint64_t)ts->tv_sec * 1000000000ULL + (uint64_t)ts->tv_nsec;
}

static int s_timerfd_settime(int fd, int flags, const LinuxItimerspec *new_val, LinuxItimerspec *old_val) {
  if (!new_val) { ohos_set_errno(EFAULT); return -1; }
  if (new_val->it_value.tv_sec < 0 || new_val->it_value.tv_nsec < 0 ||
      new_val->it_value.tv_nsec >= 1000000000L || new_val->it_interval.tv_sec < 0 ||
      new_val->it_interval.tv_nsec < 0 || new_val->it_interval.tv_nsec >= 1000000000L) {
    ohos_set_errno(EINVAL);
    return -1;
  }
  OhosTimerFd *t = tfd_acquire(fd);
  if (!t) { ohos_set_errno(EINVAL); return -1; }
  if (old_val) tfd_fill_remaining_locked(t, old_val);

  tfd_cancel_timer_locked(t);
  t->expirations = 0;
  char drain[64];
  while (recv(t->rd, drain, sizeof drain, MSG_DONTWAIT) > 0) {}

  uint64_t val_ns = tfd_timespec_to_ns_clamped(&new_val->it_value);
  uint64_t int_ns = tfd_timespec_to_ns_clamped(&new_val->it_interval);
  t->interval_ns = int_ns;

  if (val_ns == 0) {
    t->next_fire_ns = 0;
    tfd_release(t);
    return 0;
  }

  uint64_t delay_ns = val_ns;
  if (flags & 1 /* TFD_TIMER_ABSTIME */) {
    uint64_t now = tfd_now_ns(t->clockid);
    delay_ns = (val_ns > now) ? (val_ns - now) : 0;
  }

  /* 立即到期或极短唤醒（如 Flutter WakeUp(TimePoint::Now()) 传 tv_sec=0,tv_nsec=1）：
   * 在锁内同步写 socketpair 唤醒 epoll/uv_poll，杜绝 GCD 异步延迟期间被并发 cancel 吞掉唤醒导致 Raster 死锁！ */
  if (delay_ns <= 1000ULL) {
    t->expirations = 1;
    char b = 1;
    (void)send(t->wr, &b, 1, MSG_DONTWAIT);
    pthread_cond_broadcast(&t->cv);
    if (int_ns == 0) {
      t->next_fire_ns = 0;
      tfd_release(t);
      return 0;
    }
    delay_ns = int_ns;
  }

  if (delay_ns > (uint64_t)(INT64_MAX / 2)) delay_ns = (uint64_t)(INT64_MAX / 2);
  t->next_fire_ns = tfd_now_ns(1) + delay_ns;

  dispatch_source_t src = dispatch_source_create(
      DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0));
  if (!src) {
    t->next_fire_ns = 0;
    tfd_release(t);
    ohos_set_errno(ENOMEM);
    return -1;
  }
  t->timer = src;
  t->waiters++; /* timer 持有引用，在 cancel_handler 中归还 */
  dispatch_source_set_timer(src, dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay_ns),
                            int_ns ? int_ns : DISPATCH_TIME_FOREVER, 10000ULL);
  dispatch_source_set_event_handler(src, ^{
    pthread_mutex_lock(&t->mu);
    if (!t->dead && t->timer == src) {
      t->expirations++;
      if (t->interval_ns) {
        t->next_fire_ns = tfd_now_ns(1) + t->interval_ns;
      } else {
        t->next_fire_ns = 0;
      }
      char b = 1;
      (void)send(t->wr, &b, 1, MSG_DONTWAIT);
      pthread_cond_broadcast(&t->cv);
    }
    pthread_mutex_unlock(&t->mu);
  });
  dispatch_source_set_cancel_handler(src, ^{
    pthread_mutex_lock(&t->mu);
    tfd_release(t);
  });
  dispatch_resume(src);
  tfd_release(t);
  return 0;
}

static ssize_t tfd_read_locked(OhosTimerFd *t, void *buf, size_t n) {
  if (n < 8) {
    tfd_release(t);
    ohos_set_errno(EINVAL);
    return -1;
  }
  while (!t->expirations) {
    if (t->dead) {
      tfd_release(t);
      ohos_set_errno(EBADF);
      return -1;
    }
    if (fd_is_nonblock(t->rd)) {
      tfd_release(t);
      ohos_set_errno(EAGAIN);
      return -1;
    }
    pthread_cond_wait(&t->cv, &t->mu);
  }
  uint64_t exp = t->expirations;
  t->expirations = 0;
  char drain[64];
  while (recv(t->rd, drain, sizeof drain, MSG_DONTWAIT) > 0) {}
  tfd_release(t);
  memcpy(buf, &exp, 8);
  return 8;
}

static void tfd_on_close(int fd) {
  if ((unsigned)fd >= MAX_EFD_FDS || !g_tfd_mark[fd]) return;
  pthread_mutex_lock(&g_tfd_mu);
  OhosTimerFd **pp = &g_tfds, *t = NULL;
  while (*pp && (*pp)->rd != fd) pp = &(*pp)->next;
  if (*pp) {
    t = *pp;
    *pp = t->next;
    g_tfd_mark[fd] = 0;
    pthread_mutex_lock(&t->mu);
    t->waiters++;
  }
  pthread_mutex_unlock(&g_tfd_mu);
  if (!t) return;
  t->dead = 1;
  tfd_cancel_timer_locked(t);
  close(t->wr);
  pthread_cond_broadcast(&t->cv);
  tfd_release(t);
}

/* --------------------------------------------------------------------------
 * epoll (基于 macOS kqueue，ARM64 Linux struct epoll_event 为 16 字节非 packed)
 * -------------------------------------------------------------------------- */
typedef struct {
  uint32_t events;
  uint32_t pad;
  uint64_t data;
} LinuxEpollEvent;
_Static_assert(sizeof(LinuxEpollEvent) == 16, "ARM64 epoll_event size");

typedef struct {
  uint32_t events;
  unsigned char added;
  unsigned char sock;
} EpReg;

typedef struct {
  int cap;
  EpReg *regs;
  int refs;
} EpShared;

typedef struct EpollInst {
  int kq;
  EpShared *shared;
  struct EpollInst *next;
} EpollInst;

static EpollInst *g_epolls = NULL;
static pthread_mutex_t g_ep_mu = PTHREAD_MUTEX_INITIALIZER;

static EpollInst *ep_find_locked(int epfd) {
  for (EpollInst *e = g_epolls; e; e = e->next) {
    if (e->kq == epfd) return e;
  }
  return NULL;
}

static int ep_create_impl(int flags) {
  if (flags & ~L_EPOLL_CLOEXEC) {
    ohos_set_errno(EINVAL);
    return -1;
  }
  int kq = kqueue();
  if (kq < 0) {
    ohos_set_errno(errno);
    return -1;
  }
  if (flags & L_EPOLL_CLOEXEC) fcntl(kq, F_SETFD, FD_CLOEXEC);
  EpollInst *ep = calloc(1, sizeof *ep);
  EpShared *sh = calloc(1, sizeof *sh);
  if (!ep || !sh) {
    free(ep);
    free(sh);
    close(kq);
    ohos_set_errno(ENOMEM);
    return -1;
  }
  ep->kq = kq;
  ep->shared = sh;
  sh->refs = 1;
  pthread_mutex_lock(&g_ep_mu);
  ep->next = g_epolls;
  g_epolls = ep;
  pthread_mutex_unlock(&g_ep_mu);
  return kq;
}

static int s_epoll_create1(int flags) { return ep_create_impl(flags); }
static int s_epoll_create(int size) {
  if (size <= 0) {
    ohos_set_errno(EINVAL);
    return -1;
  }
  return ep_create_impl(0);
}

static void ep_on_close(int fd) {
  if (fd < 0) return;
  pthread_mutex_lock(&g_ep_mu);
  for (EpollInst **pp = &g_epolls; *pp;) {
    EpollInst *e = *pp;
    if (e->kq == fd) {
      *pp = e->next;
      if (--e->shared->refs == 0) {
        free(e->shared->regs);
        free(e->shared);
      }
      free(e);
      continue;
    }
    if (fd < e->shared->cap) e->shared->regs[fd].added = 0;
    pp = &e->next;
  }
  pthread_mutex_unlock(&g_ep_mu);
}

int ohos_events_duplicated(int fd, int copy) {
  if (copy < 0 || copy == fd) return copy;
  int saved = errno;
  ohos_ashmem_on_dup(fd, copy);
  pthread_mutex_lock(&g_ep_mu);
  EpollInst *e = ep_find_locked(fd);
  if (e) {
    EpollInst *d = calloc(1, sizeof *d);
    if (d) {
      d->kq = copy;
      d->shared = e->shared;
      d->shared->refs++;
      d->next = g_epolls;
      g_epolls = d;
    }
  }
  pthread_mutex_unlock(&g_ep_mu);
  errno = saved;
  return copy;
}

static int s_epoll_ctl(int epfd, int op, int fd, LinuxEpollEvent *ev) {
  struct stat st;
  if (fstat(epfd, &st) != 0 || fstat(fd, &st) != 0) {
    ohos_set_errno(EBADF);
    return -1;
  }
  if (op < 1 || op > 3 || (op != 2 && !ev)) {
    ohos_set_errno(op < 1 || op > 3 ? EINVAL : EFAULT);
    return -1;
  }
  if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) {
    ohos_set_errno(EPERM);
    return -1;
  }
  pthread_mutex_lock(&g_ep_mu);
  EpollInst *e = ep_find_locked(epfd);
  EpollInst *target = ep_find_locked(fd);
  if (!e || (target && target->shared == e->shared)) {
    pthread_mutex_unlock(&g_ep_mu);
    ohos_set_errno(EINVAL);
    return -1;
  }
  if (fd >= e->shared->cap) {
    int cap = e->shared->cap ? e->shared->cap : 64;
    while (cap <= fd) cap *= 2;
    EpReg *r = realloc(e->shared->regs, (size_t)cap * sizeof *r);
    if (!r) {
      pthread_mutex_unlock(&g_ep_mu);
      ohos_set_errno(ENOMEM);
      return -1;
    }
    memset(r + e->shared->cap, 0, (size_t)(cap - e->shared->cap) * sizeof *r);
    e->shared->regs = r;
    e->shared->cap = cap;
  }
  EpReg *reg = &e->shared->regs[fd];
  if (op == 1 && reg->added) {
    pthread_mutex_unlock(&g_ep_mu);
    ohos_set_errno(EEXIST);
    return -1;
  }
  if (op != 1 && !reg->added) {
    pthread_mutex_unlock(&g_ep_mu);
    ohos_set_errno(ENOENT);
    return -1;
  }

  struct kevent ch[2], out[2];
  int n = 0;
  static const struct timespec zero = {0, 0};

  if (op == 2) {
    EV_SET(&ch[n++], fd, EVFILT_READ, EV_DELETE | EV_RECEIPT, 0, 0, NULL);
    EV_SET(&ch[n++], fd, EVFILT_WRITE, EV_DELETE | EV_RECEIPT, 0, 0, NULL);
    reg->added = 0;
    kevent(e->kq, ch, n, out, 2, &zero);
    pthread_mutex_unlock(&g_ep_mu);
    return 0;
  }

  uint32_t want = ev->events;
  void *udata = (void *)(uintptr_t)ev->data;
  unsigned short kflags = (unsigned short)(EV_ADD | EV_ENABLE | EV_RECEIPT |
                                           (want & L_EPOLLET ? EV_CLEAR : 0) |
                                           (want & L_EPOLLONESHOT ? EV_DISPATCH : 0));
  int is_sock = S_ISSOCK(st.st_mode);
  int rd = (want & L_EPOLLIN) || ((want & L_EPOLLRDHUP) && is_sock);
  int wr = (want & L_EPOLLOUT) != 0;
  unsigned fflags = (!(want & L_EPOLLIN) && is_sock) ? NOTE_LOWAT : 0;

  if (rd) EV_SET(&ch[n++], fd, EVFILT_READ, kflags, fflags, fflags ? INT32_MAX : 0, udata);
  else if (op == 3) EV_SET(&ch[n++], fd, EVFILT_READ, EV_DELETE | EV_RECEIPT, 0, 0, NULL);

  if (wr) EV_SET(&ch[n++], fd, EVFILT_WRITE, kflags, 0, 0, udata);
  else if (op == 3) EV_SET(&ch[n++], fd, EVFILT_WRITE, EV_DELETE | EV_RECEIPT, 0, 0, NULL);

  int got = n ? kevent(e->kq, ch, n, out, 2, &zero) : 0;
  int err = 0, refused = 0;
  for (int i = 0; i < got; i++) {
    if (!(out[i].flags & EV_ERROR) || !out[i].data) continue;
    if (ch[i].flags & EV_DELETE) continue;
    refused++;
    err = (int)out[i].data;
  }
  int asked = rd + wr;
  if (got < 0) err = errno;
  else if (!asked || refused < asked) err = 0;
  if (err) {
    pthread_mutex_unlock(&g_ep_mu);
    ohos_set_errno(err);
    return -1;
  }
  reg->events = want;
  reg->added = 1;
  reg->sock = (unsigned char)is_sock;
  pthread_mutex_unlock(&g_ep_mu);
  return 0;
}

static int64_t monotonic_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int s_epoll_wait(int epfd, LinuxEpollEvent *events, int maxevents, int timeout) {
  if (maxevents <= 0 || !events) {
    ohos_set_errno(EINVAL);
    return -1;
  }
  struct stat st;
  if (fstat(epfd, &st) != 0) {
    ohos_set_errno(EBADF);
    return -1;
  }
  pthread_mutex_lock(&g_ep_mu);
  int valid = (ep_find_locked(epfd) != NULL);
  pthread_mutex_unlock(&g_ep_mu);
  if (!valid) {
    ohos_set_errno(EINVAL);
    return -1;
  }

  struct kevent stackbuf[64];
  struct kevent *kev = maxevents <= 64 ? stackbuf : malloc((size_t)maxevents * sizeof *kev);
  if (!kev) {
    ohos_set_errno(ENOMEM);
    return -1;
  }
  int64_t deadline = timeout >= 0 ? monotonic_ms() + timeout : 0;
  int out = 0;
  for (;;) {
    struct timespec ts, *tp = NULL;
    if (timeout >= 0) {
      int64_t left = deadline - monotonic_ms();
      if (left < 0) left = 0;
      ts.tv_sec = left / 1000;
      ts.tv_nsec = (left % 1000) * 1000000;
      tp = &ts;
    }
    int n = kevent(epfd, NULL, 0, kev, maxevents, tp);
    if (n < 0) {
      int e = errno;
      if (kev != stackbuf) free(kev);
      ohos_set_errno(e);
      return -1;
    }
    pthread_mutex_lock(&g_ep_mu);
    EpollInst *ep = ep_find_locked(epfd);
    for (int i = 0; ep && i < n; i++) {
      int fd = (int)kev[i].ident;
      if (kev[i].flags & EV_ERROR) continue;
      if (fd < 0 || fd >= ep->shared->cap || !ep->shared->regs[fd].added) continue;
      EpReg *reg = &ep->shared->regs[fd];
      uint32_t bits = 0;
      int eof = (kev[i].flags & EV_EOF) != 0;
      if (kev[i].filter == EVFILT_READ) {
        if (reg->sock) bits |= (kev[i].data > 0 || eof ? L_EPOLLIN : 0) | (eof ? L_EPOLLRDHUP : 0);
        else bits |= (kev[i].data > 0 ? L_EPOLLIN : 0) | (eof ? L_EPOLLHUP : 0);
        if (eof && kev[i].fflags) bits |= L_EPOLLERR;
      } else if (kev[i].filter == EVFILT_WRITE) {
        bits |= L_EPOLLOUT;
        if (eof) {
          bits |= reg->sock ? L_EPOLLHUP : L_EPOLLERR;
          if (kev[i].fflags) bits |= L_EPOLLERR;
        }
      }
      bits &= reg->events | L_EPOLLHUP | L_EPOLLERR;
      if (!bits) continue;
      int j = 0;
      while (j < out && events[j].pad != (uint32_t)fd) j++;
      if (j == out) {
        events[out].events = 0;
        events[out].pad = (uint32_t)fd;
        events[out].data = (uint64_t)(uintptr_t)kev[i].udata;
        out++;
      }
      events[j].events |= bits;
    }
    pthread_mutex_unlock(&g_ep_mu);
    if (out || n == 0 || !ep) break;
    if (timeout >= 0 && monotonic_ms() >= deadline) break;
  }
  for (int i = 0; i < out; i++) events[i].pad = 0;
  if (kev != stackbuf) free(kev);
  return out;
}

static int s_epoll_pwait(int epfd, LinuxEpollEvent *events, int maxevents, int timeout, const void *sigmask) {
  (void)sigmask;
  return s_epoll_wait(epfd, events, maxevents, timeout);
}

static int s_epoll_pwait2(int epfd, LinuxEpollEvent *events, int maxevents,
                          const struct timespec *timeout, const void *sigmask) {
  (void)sigmask;
  int ms = -1;
  if (timeout) {
    int64_t v = (int64_t)timeout->tv_sec * 1000 + (timeout->tv_nsec + 999999) / 1000000;
    ms = v > INT32_MAX ? INT32_MAX : (v < 0 ? 0 : (int)v);
  }
  return s_epoll_wait(epfd, events, maxevents, ms);
}

/* --------------------------------------------------------------------------
 * read / write / close / dup* 联动事件表
 * -------------------------------------------------------------------------- */
ssize_t ohos_events_read(int fd, void *buf, size_t n) {
  OhosEventFd *e = efd_acquire(fd);
  if (e) return efd_read_locked(e, buf, n);
  OhosTimerFd *t = tfd_acquire(fd);
  if (t) return tfd_read_locked(t, buf, n);
  ssize_t r = read(fd, buf, n);
  if (r < 0) ohos_set_errno(errno);
  return r;
}

ssize_t ohos_events_write(int fd, const void *buf, size_t n) {
  OhosEventFd *e = efd_acquire(fd);
  if (e) return efd_write_locked(e, buf, n);
  ssize_t r = write(fd, buf, n);
  if (r < 0) ohos_set_errno(errno);
  return r;
}

int ohos_events_close(int fd) {
  if (fd >= 0) {
    efd_on_close(fd);
    tfd_on_close(fd);
    ep_on_close(fd);
    ohos_ashmem_on_close(fd);
  }
  int r = close(fd);
  if (r < 0) ohos_set_errno(errno);
  return r;
}

static int s_dup(int fd) {
  int r = ohos_events_duplicated(fd, dup(fd));
  if (r < 0) ohos_set_errno(errno);
  return r;
}

static int s_dup2(int oldfd, int newfd) {
  if (oldfd != newfd && fcntl(oldfd, F_GETFD) >= 0) {
    efd_on_close(newfd);
    tfd_on_close(newfd);
    ep_on_close(newfd);
    ohos_ashmem_on_close(newfd);
  }
  int r = ohos_events_duplicated(oldfd, dup2(oldfd, newfd));
  if (r < 0) ohos_set_errno(errno);
  return r;
}

static int s_dup3(int oldfd, int newfd, int flags) {
  if (oldfd == newfd || (flags & ~L_O_CLOEXEC)) {
    ohos_set_errno(EINVAL);
    return -1;
  }
  int r = s_dup2(oldfd, newfd);
  if (r >= 0 && (flags & L_O_CLOEXEC)) fcntl(r, F_SETFD, FD_CLOEXEC);
  return r;
}

/* --------------------------------------------------------------------------
 * futex (macOS 14.4+ os_sync_wait_on_address / os_sync_wake_by_address_*)
 * -------------------------------------------------------------------------- */
enum {
  L_FUTEX_WAIT = 0,
  L_FUTEX_WAKE = 1,
  L_FUTEX_WAIT_BITSET = 9,
  L_FUTEX_WAKE_BITSET = 10,
  L_FUTEX_CMD_MASK = 0x7f,
  L_FUTEX_CLOCK_REALTIME = 256,
};

static int64_t clamp_nanos(int64_t sec, int64_t nsec) {
  if (sec > 1000000000LL) return 1000000000000000000LL;
  if (sec < -1000000000LL) return -1;
  return sec * 1000000000LL + nsec;
}

long ohos_futex(uint32_t *uaddr, int operation, uint32_t val, const struct timespec *timeout) {
  if (!uaddr || ((uintptr_t)uaddr & 3u)) return -22; /* -EINVAL */
  int op = operation & L_FUTEX_CMD_MASK;
  if (op == L_FUTEX_WAKE || op == L_FUTEX_WAKE_BITSET) {
    if ((int)val <= 0) return 0;
    int r = (val == 1) ? os_sync_wake_by_address_any(uaddr, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE)
                       : os_sync_wake_by_address_all(uaddr, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
    return (r == 0) ? 1 : 0;
  }
  if (op != L_FUTEX_WAIT && op != L_FUTEX_WAIT_BITSET) return -38; /* -ENOSYS */

  if (atomic_load((_Atomic uint32_t *)uaddr) != val) return -11; /* -EAGAIN */
  if (timeout && (timeout->tv_sec < 0 || timeout->tv_nsec < 0 || timeout->tv_nsec >= 1000000000L)) {
    return -22;
  }

  int64_t ns = 0;
  if (timeout) {
    if (op == L_FUTEX_WAIT) {
      ns = clamp_nanos(timeout->tv_sec, timeout->tv_nsec);
    } else {
      struct timespec now;
      clock_gettime((operation & L_FUTEX_CLOCK_REALTIME) ? CLOCK_REALTIME : CLOCK_MONOTONIC, &now);
      ns = clamp_nanos(timeout->tv_sec - now.tv_sec, timeout->tv_nsec - now.tv_nsec);
    }
    if (ns <= 0) return -110; /* -ETIMEDOUT */
  }

  int r = timeout
              ? os_sync_wait_on_address_with_timeout(uaddr, val, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE,
                                                     OS_CLOCK_MACH_ABSOLUTE_TIME, (uint64_t)ns)
              : os_sync_wait_on_address(uaddr, val, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE);
  return r < 0 ? -(long)ohos_errno_to_linux(errno) : 0;
}

typedef struct {
  const char *name;
  void *fn;
} SymEntry;

void *ohos_events_lookup(const char *name) {
  static const SymEntry tbl[] = {
      {"pipe2", (void *)s_pipe2},
      {"eventfd", (void *)s_eventfd},
      {"eventfd_read", (void *)s_eventfd_read},
      {"eventfd_write", (void *)s_eventfd_write},
      {"timerfd_create", (void *)s_timerfd_create},
      {"timerfd_settime", (void *)s_timerfd_settime},
      {"timerfd_gettime", (void *)s_timerfd_gettime},
      {"__timerfd_settime64", (void *)s_timerfd_settime},
      {"__timerfd_gettime64", (void *)s_timerfd_gettime},
      {"epoll_create", (void *)s_epoll_create},
      {"epoll_create1", (void *)s_epoll_create1},
      {"epoll_ctl", (void *)s_epoll_ctl},
      {"epoll_wait", (void *)s_epoll_wait},
      {"epoll_pwait", (void *)s_epoll_pwait},
      {"epoll_pwait2", (void *)s_epoll_pwait2},
      {"read", (void *)ohos_events_read},
      {"write", (void *)ohos_events_write},
      {"close", (void *)ohos_events_close},
      {"dup", (void *)s_dup},
      {"dup2", (void *)s_dup2},
      {"dup3", (void *)s_dup3},
  };
  for (size_t i = 0; i < sizeof tbl / sizeof tbl[0]; i++) {
    if (!strcmp(tbl[i].name, name)) return tbl[i].fn;
  }
  return NULL;
}
