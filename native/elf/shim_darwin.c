#include "ohos_internal.h"

#include <CommonCrypto/CommonDigest.h>
#include <crt_externs.h>
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <fenv.h>
#include <fnmatch.h>
#include <glob.h>
#include <inttypes.h>
#include <libgen.h>
#include <limits.h>
#include <locale.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <malloc/malloc.h>
#include <math.h>
#include <nl_types.h>
#include <pthread.h>
#include <regex.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>
#include <wchar.h>
#include <wctype.h>
#include <xlocale.h>

/* --------------------------------------------------------------------------
 * 1. Linux/musl <-> Darwin errno 双向映射与线程本地 __errno_location
 * -------------------------------------------------------------------------- */
static const short g_errno_l2d[134] = {
    [1] = EPERM,       [2] = ENOENT,       [3] = ESRCH,           [4] = EINTR,         [5] = EIO,
    [6] = ENXIO,       [7] = E2BIG,        [8] = ENOEXEC,         [9] = EBADF,         [10] = ECHILD,
    [11] = EAGAIN,     [12] = ENOMEM,      [13] = EACCES,         [14] = EFAULT,       [15] = ENOTBLK,
    [16] = EBUSY,      [17] = EEXIST,      [18] = EXDEV,          [19] = ENODEV,       [20] = ENOTDIR,
    [21] = EISDIR,     [22] = EINVAL,      [23] = ENFILE,         [24] = EMFILE,       [25] = ENOTTY,
    [26] = ETXTBSY,    [27] = EFBIG,       [28] = ENOSPC,         [29] = ESPIPE,       [30] = EROFS,
    [31] = EMLINK,     [32] = EPIPE,       [33] = EDOM,           [34] = ERANGE,       [35] = EDEADLK,
    [36] = ENAMETOOLONG,[37] = ENOLCK,     [38] = ENOSYS,         [39] = ENOTEMPTY,    [40] = ELOOP,
    [42] = ENOMSG,     [43] = EIDRM,       [61] = ENODATA,        [62] = ETIME,        [71] = EPROTO,
    [74] = EBADMSG,    [75] = EOVERFLOW,   [84] = EILSEQ,         [88] = ENOTSOCK,
    [89] = EDESTADDRREQ,[90] = EMSGSIZE,   [91] = EPROTOTYPE,     [92] = ENOPROTOOPT,  [93] = EPROTONOSUPPORT,
    [94] = ESOCKTNOSUPPORT,[95] = EOPNOTSUPP,[97] = EAFNOSUPPORT, [98] = EADDRINUSE,   [99] = EADDRNOTAVAIL,
    [100] = ENETDOWN,  [101] = ENETUNREACH,[102] = ENETRESET,     [103] = ECONNABORTED,[104] = ECONNRESET,
    [105] = ENOBUFS,   [106] = EISCONN,    [107] = ENOTCONN,      [108] = ESHUTDOWN,   [109] = ETOOMANYREFS,
    [110] = ETIMEDOUT, [111] = ECONNREFUSED,[112] = EHOSTDOWN,    [113] = EHOSTUNREACH,[114] = EALREADY,
    [115] = EINPROGRESS,[125] = ECANCELED,
};

static unsigned char g_errno_d2l[ELAST + 1];

__attribute__((constructor)) static void init_errno_tables(void) {
  signal(SIGPIPE, SIG_IGN);
  for (int l = 133; l > 0; l--) {
    if (g_errno_l2d[l] > 0 && g_errno_l2d[l] <= ELAST) {
      g_errno_d2l[g_errno_l2d[l]] = (unsigned char)l;
    }
  }
  if (ENOTSUP <= ELAST) g_errno_d2l[ENOTSUP] = 95;
}

int ohos_errno_to_host(int linux_errno) {
  return (linux_errno > 0 && linux_errno < 134 && g_errno_l2d[linux_errno]) ? g_errno_l2d[linux_errno] : linux_errno;
}

int ohos_errno_to_linux(int host_errno) {
  return (host_errno > 0 && host_errno <= ELAST && g_errno_d2l[host_errno]) ? g_errno_d2l[host_errno] : host_errno;
}

static __thread int t_musl_errno = 0;
static __thread int t_musl_last = 0;

int *ohos_errno_location(void) {
  if (t_musl_errno != t_musl_last) errno = ohos_errno_to_host(t_musl_errno);
  t_musl_errno = t_musl_last = ohos_errno_to_linux(errno);
  return &t_musl_errno;
}

void ohos_set_errno(int host_errno) {
  errno = host_errno;
  t_musl_errno = t_musl_last = ohos_errno_to_linux(host_errno);
}

void ohos_errno_restore(int host_err, int linux_err) {
  errno = host_err;
  t_musl_errno = t_musl_last = linux_err;
}

/* --------------------------------------------------------------------------
 * 2. 沙箱路径重映射与虚拟 /proc/self/ 伪文件生成
 * -------------------------------------------------------------------------- */
#define MAX_PATH_MAPS 32
typedef struct {
  char virt[256];
  char host[768];
  size_t vlen;
} PathMap;

static PathMap g_path_maps[MAX_PATH_MAPS];
static int g_path_map_count = 0;
static pthread_mutex_t g_path_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_proc_name[128] = "com.hapsim.app";

void ohos_elf_set_process_name(const char *bundle_name) {
  if (!bundle_name || !bundle_name[0]) return;
  pthread_mutex_lock(&g_path_mu);
  strlcpy(g_proc_name, bundle_name, sizeof g_proc_name);
  pthread_mutex_unlock(&g_path_mu);
}

int ohos_elf_add_path_map(const char *virtual_prefix, const char *host_prefix) {
  if (!virtual_prefix || !host_prefix || !virtual_prefix[0] || !host_prefix[0]) return -1;
  pthread_mutex_lock(&g_path_mu);
  for (int i = 0; i < g_path_map_count; i++) {
    if (strcmp(g_path_maps[i].virt, virtual_prefix) == 0) {
      strlcpy(g_path_maps[i].host, host_prefix, sizeof g_path_maps[i].host);
      pthread_mutex_unlock(&g_path_mu);
      return 0;
    }
  }
  if (g_path_map_count >= MAX_PATH_MAPS) {
    pthread_mutex_unlock(&g_path_mu);
    return -1;
  }
  PathMap *pm = &g_path_maps[g_path_map_count++];
  strlcpy(pm->virt, virtual_prefix, sizeof pm->virt);
  strlcpy(pm->host, host_prefix, sizeof pm->host);
  pm->vlen = strlen(pm->virt);
  pthread_mutex_unlock(&g_path_mu);
  return 0;
}

/* --------------------------------------------------------------------------
 * 2b. macOS 真实 CA 根证书拆分哈希目录 + 干净 DNS /etc/resolv.conf 懒初始化
 *     支持 OpenSSL/BoringSSL 三种模式：单文件 bundle、按 <8hex>.0 查表、opendir 全扫描
 * -------------------------------------------------------------------------- */
static pthread_mutex_t g_ca_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_ca_ready = 0;
static char g_ca_dir[256] = "";
static int g_resolv_ready = 0;
static char g_resolv_path[256] = "";

static int b64_val(unsigned char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

static size_t pem_b64_decode(const char *s, size_t slen, uint8_t *out, size_t cap) {
  uint32_t acc = 0;
  int bits = 0;
  size_t n = 0;
  for (size_t i = 0; i < slen; i++) {
    int v = b64_val((unsigned char)s[i]);
    if (v < 0) continue;
    acc = (acc << 6) | (uint32_t)v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (n < cap) out[n++] = (uint8_t)((acc >> bits) & 0xffu);
    }
  }
  return n;
}

static int asn1_read_tlv(const uint8_t *buf, size_t len, size_t pos,
                         uint8_t *tag, size_t *hdr_len, size_t *val_len) {
  if (pos + 2 > len) return 0;
  *tag = buf[pos];
  uint8_t b = buf[pos + 1];
  if (!(b & 0x80u)) {
    *hdr_len = 2;
    *val_len = b;
  } else {
    size_t n = b & 0x7fu;
    if (n == 0 || n > 4 || pos + 2 + n > len) return 0;
    size_t v = 0;
    for (size_t i = 0; i < n; i++) v = (v << 8) | buf[pos + 2 + i];
    *hdr_len = 2 + n;
    *val_len = v;
  }
  return pos + *hdr_len + *val_len <= len;
}

static size_t asn1_write_len(uint8_t *out, size_t cap, size_t v) {
  if (v < 128) {
    if (cap >= 1) out[0] = (uint8_t)v;
    return 1;
  }
  uint8_t tmp[4];
  size_t n = 0;
  while (v > 0 && n < 4) { tmp[n++] = (uint8_t)(v & 0xffu); v >>= 8; }
  if (cap >= 1 + n) {
    out[0] = (uint8_t)(0x80u | n);
    for (size_t i = 0; i < n; i++) out[1 + i] = tmp[n - 1 - i];
  }
  return 1 + n;
}

/* OpenSSL X509_NAME_hash (SHA-1 canonical) + X509_NAME_hash_old (MD5 raw DER) */
static int x509_subject_hashes(const uint8_t *der, size_t der_len, uint32_t *h_new, uint32_t *h_old) {
  uint8_t tag;
  size_t hl, vl, pos = 0;
  /* Certificate SEQUENCE */
  if (!asn1_read_tlv(der, der_len, pos, &tag, &hl, &vl) || tag != 0x30) return 0;
  pos += hl;
  size_t cert_end = pos + vl;
  /* TBSCertificate SEQUENCE */
  if (!asn1_read_tlv(der, cert_end, pos, &tag, &hl, &vl) || tag != 0x30) return 0;
  pos += hl;
  size_t tbs_end = pos + vl;
  /* Optional [0] version */
  if (!asn1_read_tlv(der, tbs_end, pos, &tag, &hl, &vl)) return 0;
  if (tag == 0xa0) pos += hl + vl;
  /* skip serialNumber, signature, issuer, validity (4 fields) -> reach Subject! */
  for (int skip = 0; skip < 4; skip++) {
    if (!asn1_read_tlv(der, tbs_end, pos, &tag, &hl, &vl)) return 0;
    pos += hl + vl;
  }
  /* Subject SEQUENCE */
  if (!asn1_read_tlv(der, tbs_end, pos, &tag, &hl, &vl) || tag != 0x30) return 0;
  const uint8_t *subj_raw = der + pos;
  size_t subj_raw_len = hl + vl;

  /* 1. legacy MD5 hash over raw Subject DER */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  unsigned char md5[CC_MD5_DIGEST_LENGTH];
  CC_MD5(subj_raw, (CC_LONG)subj_raw_len, md5);
#pragma clang diagnostic pop
  *h_old = (uint32_t)md5[0] | ((uint32_t)md5[1] << 8) | ((uint32_t)md5[2] << 16) | ((uint32_t)md5[3] << 24);

  /* 2. canonical SHA-1 hash over normalized RDN SETs (without outer 0x30 SEQUENCE) */
  uint8_t canon[4096];
  size_t clen = 0;
  size_t sp = pos + hl, send = pos + hl + vl;
  while (sp < send) {
    uint8_t stag;
    size_t shl, svl;
    if (!asn1_read_tlv(der, send, sp, &stag, &shl, &svl) || stag != 0x31) return 0;
    uint8_t setbuf[2048];
    size_t setlen = 0;
    size_t ap = sp + shl, aend = sp + shl + svl;
    while (ap < aend) {
      uint8_t atag;
      size_t ahl, avl;
      if (!asn1_read_tlv(der, aend, ap, &atag, &ahl, &avl) || atag != 0x30) return 0;
      size_t fp = ap + ahl, fend = ap + ahl + avl;
      uint8_t otag, vtag;
      size_t ohl, ovl, vhl, vvl;
      if (!asn1_read_tlv(der, fend, fp, &otag, &ohl, &ovl)) return 0;
      size_t vp = fp + ohl + ovl;
      if (!asn1_read_tlv(der, fend, vp, &vtag, &vhl, &vvl)) return 0;

      uint8_t valbuf[1024];
      size_t valout = 0;
      uint8_t out_vtag = vtag;
      int is_str = (vtag == 0x0c || vtag == 0x13 || vtag == 0x14 || vtag == 0x16 || vtag == 0x1e || vtag == 0x1c);
      if (is_str) {
        out_vtag = 0x0c; /* UTF8String */
        const uint8_t *vs = der + vp + vhl;
        /* 先转为 UTF-8 临时缓冲 */
        uint8_t tmp[1024];
        size_t tn = 0;
        if (vtag == 0x1e) { /* BMPString (UTF-16BE) */
          for (size_t i = 0; i + 1 < vvl && tn + 3 < sizeof tmp; i += 2) {
            uint16_t ch = (uint16_t)((vs[i] << 8) | vs[i + 1]);
            if (ch < 0x80) tmp[tn++] = (uint8_t)ch;
            else if (ch < 0x800) { tmp[tn++] = (uint8_t)(0xc0 | (ch >> 6)); tmp[tn++] = (uint8_t)(0x80 | (ch & 0x3f)); }
            else { tmp[tn++] = (uint8_t)(0xe0 | (ch >> 12)); tmp[tn++] = (uint8_t)(0x80 | ((ch >> 6) & 0x3f)); tmp[tn++] = (uint8_t)(0x80 | (ch & 0x3f)); }
          }
        } else {
          tn = vvl < sizeof tmp ? vvl : sizeof tmp;
          memcpy(tmp, vs, tn);
        }
        /* 去首尾空白、折叠连续空白为单空格、ASCII 转小写 */
        size_t s0 = 0, s1 = tn;
        while (s0 < s1 && (tmp[s0] == ' ' || tmp[s0] == '\t' || tmp[s0] == '\r' || tmp[s0] == '\n')) s0++;
        while (s1 > s0 && (tmp[s1 - 1] == ' ' || tmp[s1 - 1] == '\t' || tmp[s1 - 1] == '\r' || tmp[s1 - 1] == '\n')) s1--;
        int in_sp = 0;
        for (size_t i = s0; i < s1 && valout < sizeof valbuf; i++) {
          uint8_t c = tmp[i];
          if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!in_sp) { valbuf[valout++] = ' '; in_sp = 1; }
          } else {
            if (c >= 'A' && c <= 'Z') c = (uint8_t)(c - 'A' + 'a');
            valbuf[valout++] = c;
            in_sp = 0;
          }
        }
      } else {
        valout = vvl < sizeof valbuf ? vvl : sizeof valbuf;
        memcpy(valbuf, der + vp + vhl, valout);
      }

      /* 组装规范化 AttributeTypeAndValue SEQUENCE */
      uint8_t vlen_enc[5];
      size_t vlen_sz = asn1_write_len(vlen_enc, sizeof vlen_enc, valout);
      size_t atv_inner = (ohl + ovl) + 1 + vlen_sz + valout;
      uint8_t alen_enc[5];
      size_t alen_sz = asn1_write_len(alen_enc, sizeof alen_enc, atv_inner);
      if (setlen + 1 + alen_sz + atv_inner <= sizeof setbuf) {
        setbuf[setlen++] = 0x30;
        memcpy(setbuf + setlen, alen_enc, alen_sz); setlen += alen_sz;
        memcpy(setbuf + setlen, der + fp, ohl + ovl); setlen += ohl + ovl;
        setbuf[setlen++] = out_vtag;
        memcpy(setbuf + setlen, vlen_enc, vlen_sz); setlen += vlen_sz;
        memcpy(setbuf + setlen, valbuf, valout); setlen += valout;
      }
      ap = aend;
    }
    uint8_t slen_enc[5];
    size_t slen_sz = asn1_write_len(slen_enc, sizeof slen_enc, setlen);
    if (clen + 1 + slen_sz + setlen <= sizeof canon) {
      canon[clen++] = 0x31;
      memcpy(canon + clen, slen_enc, slen_sz); clen += slen_sz;
      memcpy(canon + clen, setbuf, setlen); clen += setlen;
    }
    sp = sp + shl + svl;
  }

  unsigned char sha1[CC_SHA1_DIGEST_LENGTH];
  CC_SHA1(canon, (CC_LONG)clen, sha1);
  *h_new = (uint32_t)sha1[0] | ((uint32_t)sha1[1] << 8) | ((uint32_t)sha1[2] << 16) | ((uint32_t)sha1[3] << 24);
  return 1;
}

static void write_ca_hash_link(const char *dir, const char *pem_name, uint32_t h) {
  char linkp[512];
  for (int idx = 0; idx < 8; idx++) {
    snprintf(linkp, sizeof linkp, "%s/%08x.%d", dir, h, idx);
    struct stat st;
    if (lstat(linkp, &st) != 0) {
      (void)symlink(pem_name, linkp);
      return;
    }
  }
}

static const char *ensure_ca_cert_dir(void) {
  if (g_ca_ready) return g_ca_dir;
  pthread_mutex_lock(&g_ca_mu);
  if (!g_ca_ready) {
    snprintf(g_ca_dir, sizeof g_ca_dir, "/tmp/hapsim_ca_certs_%u", (unsigned)getuid());
    mkdir(g_ca_dir, 0755);
    char sentinel[320];
    snprintf(sentinel, sizeof sentinel, "%s/.ready_v1", g_ca_dir);
    if (access(sentinel, R_OK) != 0) {
      FILE *fp = fopen("/etc/ssl/cert.pem", "rb");
      if (fp) {
        fseek(fp, 0, SEEK_END);
        long fsz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (fsz > 0 && fsz < 16 * 1024 * 1024) {
          char *buf = malloc((size_t)fsz + 1);
          if (buf && fread(buf, 1, (size_t)fsz, fp) == (size_t)fsz) {
            buf[fsz] = '\0';
            const char *p = buf;
            int idx = 0;
            uint8_t der[16384];
            while ((p = strstr(p, "-----BEGIN CERTIFICATE-----")) != NULL) {
              const char *b64_start = strchr(p, '\n');
              const char *end = strstr(p, "-----END CERTIFICATE-----");
              if (!b64_start || !end || end <= b64_start) break;
              const char *cert_end = end + strlen("-----END CERTIFICATE-----");
              if (*cert_end == '\r') cert_end++;
              if (*cert_end == '\n') cert_end++;
              char fname[64], fullp[512];
              snprintf(fname, sizeof fname, "ca_%03d.pem", idx);
              snprintf(fullp, sizeof fullp, "%s/%s", g_ca_dir, fname);
              FILE *of = fopen(fullp, "wb");
              if (of) {
                fwrite(p, 1, (size_t)(cert_end - p), of);
                fclose(of);
              }
              size_t dlen = pem_b64_decode(b64_start + 1, (size_t)(end - (b64_start + 1)), der, sizeof der);
              uint32_t h_new = 0, h_old = 0;
              if (dlen > 32 && x509_subject_hashes(der, dlen, &h_new, &h_old)) {
                write_ca_hash_link(g_ca_dir, fname, h_new);
                if (h_old != h_new) write_ca_hash_link(g_ca_dir, fname, h_old);
              }
              idx++;
              p = cert_end;
            }
            if (idx > 0) {
              FILE *sf = fopen(sentinel, "wb");
              if (sf) { fprintf(sf, "%d\n", idx); fclose(sf); }
            }
          }
          free(buf);
        }
        fclose(fp);
      }
    }
    g_ca_ready = 1;
  }
  pthread_mutex_unlock(&g_ca_mu);
  return g_ca_dir;
}

static const char *ensure_clean_resolv_conf(void) {
  if (g_resolv_ready) return g_resolv_path;
  pthread_mutex_lock(&g_ca_mu);
  if (!g_resolv_ready) {
    snprintf(g_resolv_path, sizeof g_resolv_path, "/tmp/hapsim_resolv_%u.conf", (unsigned)getuid());
    FILE *out = fopen(g_resolv_path, "wb");
    if (out) {
      int has_223 = 0, has_119 = 0;
      FILE *in = fopen("/etc/resolv.conf", "r");
      if (in) {
        char line[256];
        while (fgets(line, sizeof line, in)) {
          if (!strncmp(line, "nameserver", 10)) {
            /* 过滤 macOS fe80::...%en0 link-local IPv6，防止 c-ares/Cronet/Mars 解析失败或超时 */
            if (strchr(line, '%') || strstr(line, "fe80:")) continue;
            if (strstr(line, "223.5.5.5")) has_223 = 1;
            if (strstr(line, "119.29.29.29")) has_119 = 1;
            fputs(line, out);
          }
        }
        fclose(in);
      }
      if (!has_223) fputs("nameserver 223.5.5.5\n", out);
      if (!has_119) fputs("nameserver 119.29.29.29\n", out);
      fclose(out);
    }
    g_resolv_ready = 1;
  }
  pthread_mutex_unlock(&g_ca_mu);
  return g_resolv_path;
}

static void mkdir_p_host(const char *path) {
  if (!path || !path[0]) return;
  char tmp[1024];
  size_t n = strlcpy(tmp, path, sizeof tmp);
  if (n == 0 || n >= sizeof tmp) return;
  while (n > 1 && tmp[n - 1] == '/') tmp[--n] = '\0';
  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      (void)mkdir(tmp, 0755);
      *p = '/';
    }
  }
  (void)mkdir(tmp, 0755);
}

static const char *ensure_sandbox_root(void) {
  static char g_sb_root[768];
  static pthread_mutex_t g_sb_mu = PTHREAD_MUTEX_INITIALIZER;
  const char *env = getenv("HAPSIM_SANDBOX_DIR");
  if (env && env[0]) {
    pthread_mutex_lock(&g_sb_mu);
    if (strcmp(g_sb_root, env) != 0) {
      strlcpy(g_sb_root, env, sizeof g_sb_root);
      mkdir_p_host(g_sb_root);
    }
    pthread_mutex_unlock(&g_sb_mu);
    return g_sb_root;
  }
  pthread_mutex_lock(&g_sb_mu);
  if (!g_sb_root[0]) {
    snprintf(g_sb_root, sizeof g_sb_root, "/tmp/hapsim_sandbox_%u", (unsigned)getuid());
    mkdir_p_host(g_sb_root);
  }
  pthread_mutex_unlock(&g_sb_mu);
  return g_sb_root;
}

static int is_standard_sandbox_base(const char *p) {
  return !strcmp(p, "/data") || !strcmp(p, "/data/app") ||
         !strcmp(p, "/data/storage") ||
         !strcmp(p, "/data/storage/el1") || !strcmp(p, "/data/storage/el2") ||
         !strcmp(p, "/data/storage/el1/base") || !strcmp(p, "/data/storage/el2/base") ||
         !strcmp(p, "/data/storage/el1/bundle") ||
         !strcmp(p, "/data/storage/el2/base/files") ||
         !strcmp(p, "/data/storage/el2/base/cache") ||
         !strcmp(p, "/data/storage/el2/base/cache/web") ||
         !strcmp(p, "/data/storage/el2/base/temp") ||
         !strcmp(p, "/data/storage/el2/base/preferences") ||
         !strcmp(p, "/data/storage/el2/database") ||
         !strcmp(p, "/data/storage/el1/base/files") ||
         !strcmp(p, "/data/storage/el1/base/cache");
}

/* 当映射出的 *.hap / *.hsp 文件在 unpacked 目录下不存在时，自动回退查找同级 apps/<bundle>/<name>.hap
 * 覆盖微信 libxwebcore.so OhosResourceAdapterImpl::OhosResourceAdapterImpl 读取 entry.hap 触发 realpath ENOENT 导致 brk #0 */
static void resolve_hap_fallback(char *out, size_t outsz) {
  if (!out || !out[0]) return;
  size_t olen = strlen(out);
  if (olen < 5) return;
  const char *ext = out + olen - 4;
  if (strcmp(ext, ".hap") != 0 && strcmp(ext, ".hsp") != 0) return;
  if (access(out, F_OK) == 0) return;
  const char *unp = strstr(out, "/unpacked/");
  if (unp) {
    const char *after = unp + 10; /* 跳过 "/unpacked/" */
    char alt[1024];
    int n = snprintf(alt, sizeof alt, "%.*s/apps/%s", (int)(unp - out), out, after);
    if (n > 0 && (size_t)n < sizeof alt && access(alt, F_OK) == 0) {
      strlcpy(out, alt, outsz);
      return;
    }
    /* 若 host 映射指向 .../unpacked/<bundle>/entry 导致拼出 <bundle>/entry/entry.hap，则剥离中间子目录再试 */
    const char *first_slash = strchr(after, '/');
    const char *last_slash = strrchr(after, '/');
    if (first_slash && last_slash && last_slash > first_slash) {
      n = snprintf(alt, sizeof alt, "%.*s/apps/%.*s/%s",
                   (int)(unp - out), out,
                   (int)(first_slash - after), after,
                   last_slash + 1);
      if (n > 0 && (size_t)n < sizeof alt && access(alt, F_OK) == 0) {
        strlcpy(out, alt, outsz);
        return;
      }
    }
  }
  /* 兼容原生 Go 启动器临时 stage 路径 (.../work/tmp/<pid>/stage/entry/entry.hap) -> .../work/apps/<bundle>/<file> */
  const char *fname = strrchr(out, '/');
  fname = fname ? (fname + 1) : out;
  if (fname[0] && g_proc_name[0]) {
    char alt[1024];
    const char *wt = strstr(out, "/work/tmp/");
    if (wt) {
      int n = snprintf(alt, sizeof alt, "%.*s/work/apps/%s/%s",
                       (int)(wt - out), out, g_proc_name, fname);
      if (n > 0 && (size_t)n < sizeof alt && access(alt, F_OK) == 0) {
        strlcpy(out, alt, outsz);
        return;
      }
    }
    const char *root = getenv("HAPSIM_ROOT");
    if (root && root[0]) {
      int n = snprintf(alt, sizeof alt, "%s/work/apps/%s/%s", root, g_proc_name, fname);
      if (n > 0 && (size_t)n < sizeof alt && access(alt, F_OK) == 0) {
        strlcpy(out, alt, outsz);
        return;
      }
    }
  }
}

static const char *ensure_ohos_fontconfig_json(void) {
  static char path[160];
  static _Atomic int ready = 0;
  if (atomic_load(&ready)) return path;
  snprintf(path, sizeof path, "/tmp/hapsim_fontconfig_%u.json", (unsigned)getuid());
  struct stat st;
  if (stat(path, &st) != 0 || st.st_size < 64) {
    FILE *fp = fopen(path, "wb");
    if (fp) {
      static const char kFontCfg[] =
          "{\n"
          "  \"fontdir\": [\"/System/Library/Fonts/\"],\n"
          "  \"generic\": [\n"
          "    {\n"
          "      \"family\": \"HarmonyOS-Sans\",\n"
          "      \"alias\": [\n"
          "        {\"name\": \"sans-serif\", \"weight\": 0},\n"
          "        {\"name\": \"HarmonyOS Sans\", \"weight\": 0},\n"
          "        {\"name\": \"HarmonyOS Sans SC\", \"weight\": 0},\n"
          "        {\"name\": \"Roboto\", \"weight\": 0}\n"
          "      ],\n"
          "      \"adjust\": [],\n"
          "      \"file\": \"STHeiti Light.ttc\"\n"
          "    }\n"
          "  ],\n"
          "  \"fallback\": [\n"
          "    {\n"
          "      \"group\": \"fallback\",\n"
          "      \"fallback\": [\n"
          "        {\"lang\": \"zh-Hans\", \"file\": \"STHeiti Light.ttc\"},\n"
          "        {\"lang\": \"zh\", \"file\": \"Hiragino Sans GB.ttc\"},\n"
          "        {\"lang\": \"\", \"file\": \"SFNS.ttf\"}\n"
          "      ]\n"
          "    }\n"
          "  ]\n"
          "}\n";
      fwrite(kFontCfg, 1, sizeof(kFontCfg) - 1, fp);
      fclose(fp);
      struct timeval tv[2] = {{1763425800, 0}, {1763425800, 0}};
      (void)utimes(path, tv);
    }
  }
  atomic_store(&ready, 1);
  return path;
}

/* OHOS 只读系统路径/HMDFS 目录虚拟根（支撑快手 libdfp.so 等风控指纹 11 项 stat/lstat 校验） */
static void ohos_sys_ensure_dir(const char *dir, long mtime_sec) {
  struct stat st;
  if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode)) return;
  mkdir_p_host(dir);
  struct timeval tv[2] = {{mtime_sec, 0}, {mtime_sec, 0}};
  (void)utimes(dir, tv);
}

static void ohos_sys_ensure_file(const char *path, const char *content, long mtime_sec) {
  struct stat st;
  if (stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) return;
  char parent[512];
  strlcpy(parent, path, sizeof parent);
  char *slash = strrchr(parent, '/');
  if (slash && slash > parent) {
    *slash = '\0';
    mkdir_p_host(parent);
  }
  FILE *fp = fopen(path, "wb");
  if (fp) {
    fwrite(content, 1, strlen(content), fp);
    fclose(fp);
    struct timeval tv[2] = {{mtime_sec, 0}, {mtime_sec, 0}};
    (void)utimes(path, tv);
  }
}

static const char *ensure_ohos_sys_root(void) {
  static char root[128];
  static _Atomic int ready = 0;
  static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  if (atomic_load(&ready)) return root;
  pthread_mutex_lock(&mu);
  if (!atomic_load(&ready)) {
    snprintf(root, sizeof root, "/tmp/hapsim_ohos_sys_%u", (unsigned)getuid());
    char p[512];
    snprintf(p, sizeof p, "%s/mnt/hmdfs/100/non_account/cloud_merge_view/data", root);
    ohos_sys_ensure_dir(p, 1763514000L);
    snprintf(p, sizeof p, "%s/mnt/hmdfs/100/account", root);
    ohos_sys_ensure_dir(p, 1763517600L);
    snprintf(p, sizeof p, "%s/mnt/hmdfs/100/cloud", root);
    ohos_sys_ensure_dir(p, 1763521200L);
    snprintf(p, sizeof p, "%s/preload/etc/param/meta.para", root);
    ohos_sys_ensure_file(p, "const.product.preload.version=1.0.0\n", 1763427600L);
    snprintf(p, sizeof p, "%s/system/etc/group", root);
    ohos_sys_ensure_file(p, "root:x:0:\nsystem:x:1000:\n", 1763428200L);
    snprintf(p, sizeof p, "%s/system/etc/openssl.cnf", root);
    ohos_sys_ensure_file(p, "openssl_conf = openssl_init\n[openssl_init]\n", 1763428800L);
    snprintf(p, sizeof p, "%s/system/etc/dcm_server_url.conf", root);
    ohos_sys_ensure_file(p, "default_url=https://dcm.openharmony.cn\n", 1763429400L);
    snprintf(p, sizeof p, "%s/system/etc/PCID.sc", root);
    ohos_sys_ensure_file(p, "PCID=BRE-AL80-OHOS-6.0\n", 1763431200L);
    atomic_store(&ready, 1);
  }
  pthread_mutex_unlock(&mu);
  return root;
}

int ohos_map_path(const char *in, char *out, size_t outsz) {
  if (!in || !out || !outsz) return 0;
  /* 规范化末尾多余斜杠（保留 "/"） */
  char norm[1024];
  size_t inlen = strlcpy(norm, in, sizeof norm);
  if (inlen >= sizeof norm) inlen = sizeof norm - 1;
  while (inlen > 1 && norm[inlen - 1] == '/') norm[--inlen] = '\0';
  /* /data/app/el1/bundle/public/<bundle>[/<rest>] -> /data/storage/el1/bundle[/<rest>]
   * 覆盖微信 libxwebcore.so OhosResourceAdapterImpl 读取 entry.hap / resources.pak */
  char rewritten[1024];
  if (!strncmp(norm, "/data/app/el1/bundle/public/", 28)) {
    const char *after_pub = norm + 28;
    const char *slash = strchr(after_pub, '/');
    int rn = slash ? snprintf(rewritten, sizeof rewritten, "/data/storage/el1/bundle%s", slash)
                   : snprintf(rewritten, sizeof rewritten, "/data/storage/el1/bundle");
    if (rn > 0 && (size_t)rn < sizeof rewritten) {
      strlcpy(norm, rewritten, sizeof norm);
      inlen = (size_t)rn;
    }
  }
  in = norm;

  /* 1. CA 根证书单文件 bundle 映射 -> macOS 真实系统根证书 */
  if (!strcmp(in, "/etc/ssl/certs/ca-certificates.crt") ||
      !strcmp(in, "/etc/ssl/certs/cacert.pem") ||
      !strcmp(in, "/etc/ssl/cert.pem") ||
      !strcmp(in, "/etc/security/cacerts.pem") ||
      !strcmp(in, "/etc/security/certificates/cacerts.pem") ||
      !strcmp(in, "/system/etc/security/certificates/cacerts.pem")) {
    strlcpy(out, "/etc/ssl/cert.pem", outsz);
    return 1;
  }
  /* 2. CA 证书目录（支持 opendir 全扫描及 <8hex>.0 按需查表） */
  static const char *const ca_dirs[] = {
      "/system/etc/security/certificates",
      "/etc/security/certificates",
      "/system/etc/security/cacerts",
      "/etc/security/cacerts",
      "/etc/ssl/certs",
      "/data/misc/certificates/user_cacerts",
      NULL,
  };
  for (int i = 0; ca_dirs[i]; i++) {
    size_t dl = strlen(ca_dirs[i]);
    if (!strncmp(in, ca_dirs[i], dl) && (in[dl] == '\0' || in[dl] == '/')) {
      const char *host_ca = ensure_ca_cert_dir();
      snprintf(out, outsz, "%s%s", host_ca, in + dl);
      return 1;
    }
  }
  /* 3. DNS /etc/resolv.conf 干净映射（剔除 macOS fe80::...%en0） */
  if (!strcmp(in, "/etc/resolv.conf")) {
    strlcpy(out, ensure_clean_resolv_conf(), outsz);
    return 1;
  }
  /* 3.5 OHOS 系统字体与 fontconfig.json -> macOS 真实系统字体（覆盖 Flutter/Skia 中文出字） */
  if (!strcmp(in, "/system/etc/fontconfig.json") ||
      !strcmp(in, "/system/etc/productfontconfig.json")) {
    strlcpy(out, ensure_ohos_fontconfig_json(), outsz);
    return 1;
  }
  if (!strcmp(in, "/system/fonts")) {
    strlcpy(out, "/System/Library/Fonts", outsz);
    return 1;
  }
  if (!strncmp(in, "/system/fonts/", 14)) {
    snprintf(out, outsz, "/System/Library/Fonts/%s", in + 14);
    if (access(out, R_OK) != 0) {
      strlcpy(out, "/System/Library/Fonts/STHeiti Light.ttc", outsz);
    }
    return 1;
  }
  /* 3.6 OHOS 只读系统文件与 HMDFS 目录映射（快手 libdfp.so 11 项 dinfo stat/lstat 指纹） */
  if (!strcmp(in, "/system/etc/group")) {
    if (access("/etc/group", R_OK) == 0) {
      strlcpy(out, "/etc/group", outsz);
    } else {
      snprintf(out, outsz, "%s/system/etc/group", ensure_ohos_sys_root());
    }
    return 1;
  }
  if (!strcmp(in, "/system/etc/openssl.cnf")) {
    if (access("/private/etc/ssl/openssl.cnf", R_OK) == 0) {
      strlcpy(out, "/private/etc/ssl/openssl.cnf", outsz);
    } else {
      snprintf(out, outsz, "%s/system/etc/openssl.cnf", ensure_ohos_sys_root());
    }
    return 1;
  }
  if (!strcmp(in, "/system/etc/dcm_server_url.conf") ||
      !strcmp(in, "/system/etc/PCID.sc") ||
      !strcmp(in, "/preload/etc/param/meta.para")) {
    snprintf(out, outsz, "%s%s", ensure_ohos_sys_root(), in);
    return 1;
  }
  if (!strcmp(in, "/mnt/hmdfs") || !strncmp(in, "/mnt/hmdfs/", 11)) {
    snprintf(out, outsz, "%s%s", ensure_ohos_sys_root(), in);
    return 1;
  }
  /* 4. 显式注册的前缀映射（精确最长前缀匹配优先） */
  pthread_mutex_lock(&g_path_mu);
  int best = -1;
  size_t best_len = 0;
  int is_ancestor = 0;
  for (int i = 0; i < g_path_map_count; i++) {
    const PathMap *pm = &g_path_maps[i];
    if (!strncmp(in, pm->virt, pm->vlen) && (in[pm->vlen] == '/' || in[pm->vlen] == '\0')) {
      if (pm->vlen > best_len) {
        best = i;
        best_len = pm->vlen;
      }
    } else if (inlen < pm->vlen && !strncmp(pm->virt, in, inlen) && pm->virt[inlen] == '/') {
      is_ancestor = 1;
    }
  }
  if (best >= 0) {
    snprintf(out, outsz, "%s%s", g_path_maps[best].host, in + g_path_maps[best].vlen);
    pthread_mutex_unlock(&g_path_mu);
    resolve_hap_fallback(out, outsz);
    if (is_standard_sandbox_base(in)) mkdir_p_host(out);
    return 1;
  }
  pthread_mutex_unlock(&g_path_mu);

  /* 5. 虚拟沙箱祖先目录（/data, /data/storage, /data/storage/el2 等）及未注册 /data/... 路径兜底
   *    彻底杜绝 MMKV mkPath("/data/storage/el2/base/files/...") 穿透到 macOS 只读根分区报 EROFS！ */
  if (is_ancestor || !strcmp(in, "/data") || !strncmp(in, "/data/", 6)) {
    const char *sb = ensure_sandbox_root();
    if (!strcmp(in, "/data") || !strcmp(in, "/data/storage") || !strcmp(in, "/data/app") ||
        (is_ancestor && strncmp(in, "/data/", 6) != 0)) {
      snprintf(out, outsz, "%s", sb);
    } else if (!strncmp(in, "/data/storage/", 14)) {
      snprintf(out, outsz, "%s/%s", sb, in + 14);
    } else {
      snprintf(out, outsz, "%s/%s", sb, in + 1);
    }
    if (is_standard_sandbox_base(in) || is_ancestor) mkdir_p_host(out);
    return 1;
  }
  strlcpy(out, in, outsz);
  return 0;
}

static int make_mem_pipe_fd(const void *data, size_t len) {
  int fds[2];
  if (pipe(fds) != 0) return -1;
  /* 增大管道写缓冲或按块写入（/proc 内容通常 < 16KB） */
  size_t off = 0;
  while (off < len) {
    ssize_t w = write(fds[1], (const char *)data + off, len - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      break;
    }
    off += (size_t)w;
  }
  close(fds[1]);
  fcntl(fds[0], F_SETFD, FD_CLOEXEC);
  return fds[0];
}

int ohos_is_virtual_proc_path(const char *path) {
  if (!path) return 0;
  return !strncmp(path, "/proc/self/", 11) || !strcmp(path, "/proc/cpuinfo") ||
         !strcmp(path, "/proc/bootdevice/cid") ||
         !strcmp(path, "/sys/block/mmcblk0/device/cid") ||
         (!strncmp(path, "/sys/class/net/", 15) && strstr(path, "/address") != NULL);
}

int ohos_try_open_virtual_proc(const char *path, int flags) {
  (void)flags;
  if (!path) return -2;
  if (!strcmp(path, "/proc/self/auxv")) {
    const uint64_t aux[][2] = {
        {6 /* AT_PAGESZ */, 16384},
        {16 /* AT_HWCAP */, 0x1b2e7fbULL},
        {17 /* AT_CLKTCK */, 100},
        {23 /* AT_SECURE */, 0},
        {26 /* AT_HWCAP2 */, 0},
        {0, 0},
    };
    return make_mem_pipe_fd(aux, sizeof aux);
  }
  if (!strcmp(path, "/proc/self/cmdline")) {
    char buf[160];
    size_t n = (size_t)snprintf(buf, sizeof buf, "%s", g_proc_name) + 1;
    return make_mem_pipe_fd(buf, n);
  }
  if (!strcmp(path, "/proc/self/comm")) {
    char buf[64];
    int n = snprintf(buf, sizeof buf, "%.15s\n", g_proc_name);
    return make_mem_pipe_fd(buf, (size_t)n);
  }
  if (!strcmp(path, "/proc/self/status")) {
    char buf[512];
    int n = snprintf(buf, sizeof buf,
                     "Name:\t%.15s\nState:\tR (running)\nTgid:\t%d\nPid:\t%d\nPPid:\t%d\n"
                     "TracerPid:\t0\nUid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\nThreads:\t1\n",
                     g_proc_name, getpid(), getpid(), getppid(),
                     getuid(), geteuid(), getuid(), getuid(),
                     getgid(), getegid(), getgid(), getgid());
    return make_mem_pipe_fd(buf, (size_t)n);
  }
  if (!strcmp(path, "/proc/self/stat")) {
    char buf[256];
    int n = snprintf(buf, sizeof buf, "%d (%.15s) R %d %d %d 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 100 0 0\n",
                     getpid(), g_proc_name, getppid(), getpgrp(), getsid(0));
    return make_mem_pipe_fd(buf, (size_t)n);
  }
  if (!strcmp(path, "/proc/self/maps")) {
    size_t cap = 16384;
    char *buf = malloc(cap);
    if (!buf) return -1;
    size_t used = 0;
    for (OhosElfModule *m = ohos_elf_modules_head(); m; m = m->next) {
      int w = snprintf(buf + used, cap - used,
                       "%012lx-%012lx r-xp 00000000 00:00 0          %s\n",
                       (unsigned long)m->base, (unsigned long)(m->base + m->size),
                       m->path ? m->path : m->name);
      if (w > 0 && used + (size_t)w < cap) used += (size_t)w;
    }
    if (!used) {
      used = (size_t)snprintf(buf, cap, "%012lx-%012lx r-xp 00000000 00:00 0          /system/bin/appspawn\n",
                              (unsigned long)g_ohos_arena_lo, (unsigned long)(g_ohos_arena_lo + 16384));
    }
    int fd = make_mem_pipe_fd(buf, used);
    free(buf);
    return fd;
  }
  if (!strcmp(path, "/proc/cpuinfo")) {
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;
    if (ncpu > 16) ncpu = 16;
    char buf[2048];
    size_t used = 0;
    for (long i = 0; i < ncpu && used + 120 < sizeof buf; i++) {
      used += (size_t)snprintf(buf + used, sizeof buf - used,
                               "processor\t: %ld\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics\n"
                               "CPU implementer\t: 0x61\nCPU architecture: 8\n\n", i);
    }
    return make_mem_pipe_fd(buf, used);
  }
  if (!strcmp(path, "/proc/self/mountinfo")) {
    const char *mi =
        "24 1 0:21 / / ro,relatime - ext4 /dev/block/dm-0 ro,seclabel\n"
        "58 24 259:1 / /data rw,nosuid,nodev,noatime - f2fs /dev/block/by-name/userdata rw,seclabel\n";
    return make_mem_pipe_fd(mi, strlen(mi));
  }
  if (!strcmp(path, "/proc/self/pagemap")) {
    uint8_t zeros[512];
    memset(zeros, 0, sizeof zeros);
    return make_mem_pipe_fd(zeros, sizeof zeros);
  }
  if (!strcmp(path, "/proc/self/wchan")) {
    const char *w = "0\n";
    return make_mem_pipe_fd(w, strlen(w));
  }
  if (!strcmp(path, "/proc/bootdevice/cid") || !strcmp(path, "/sys/block/mmcblk0/device/cid")) {
    const char *cid = "150100444a4e4234520102a4f8b24929\n";
    return make_mem_pipe_fd(cid, strlen(cid));
  }
  if (!strncmp(path, "/sys/class/net/", 15) && strstr(path, "/address") != NULL) {
    const char *mac = "02:a4:f8:b2:49:29\n";
    return make_mem_pipe_fd(mac, strlen(mac));
  }
  return -2; /* 不是虚拟路径 */
}

ssize_t ohos_try_readlink_virtual_proc(const char *path, char *buf, size_t bufsz) {
  if (path && !strcmp(path, "/proc/self/exe")) {
    const char *exe = "/system/bin/appspawn";
    size_t n = strlen(exe);
    if (n > bufsz) n = bufsz;
    memcpy(buf, exe, n);
    return (ssize_t)n;
  }
  return -2;
}

/* --------------------------------------------------------------------------
 * 3. AAPCS64 -> Apple ARM64 变参跳板与格式化器（支持普通 printf 与 HiLog 隐私修饰符）
 * -------------------------------------------------------------------------- */
static inline uint64_t va_next_gr(OhosVaList *v) {
  if (v->gr_offs < 0) {
    uint64_t r = *(uint64_t *)(v->gr_top + v->gr_offs);
    v->gr_offs += 8;
    return r;
  }
  uint64_t r = *(uint64_t *)v->stack;
  v->stack += 8;
  return r;
}

static inline double va_next_fp(OhosVaList *v) {
  if (v->vr_offs < 0) {
    double r = *(double *)(v->vr_top + v->vr_offs);
    v->vr_offs += 16;
    return r;
  }
  double r = *(double *)v->stack;
  v->stack += 8;
  return r;
}

int ohos_musl_format(char *out, size_t cap, const char *fmt, OhosVaList *v, int ohos_hilog_privacy) {
  if (!fmt) fmt = "(null)";
  size_t n = 0;
  char tmp[512];

#define OHOS_EMIT(s, l)                                    \
  do {                                                     \
    size_t len_ = (l);                                     \
    if (out && n < cap) {                                  \
      size_t k_ = len_ < cap - n ? len_ : cap - n;         \
      memcpy(out + n, (s), k_);                            \
    }                                                      \
    n += len_;                                             \
  } while (0)

  while (*fmt) {
    if (*fmt != '%') {
      const char *e = strchr(fmt, '%');
      size_t l = e ? (size_t)(e - fmt) : strlen(fmt);
      OHOS_EMIT(fmt, l);
      fmt += l;
      continue;
    }
    char spec[64];
    int si = 0;
    spec[si++] = *fmt++;

    /* 剥离鸿蒙 HiLog 特有的 %{public} / %{private} 修饰符：
     * 淘宝 libpoplayer.so 等业务库常将含 %{public}d 的格式串直接传给 vsnprintf，
     * 若不剥离 {public}/{private} 会少消费对应整数参数，导致后续 %s 错把整数当指针调 strlen 引发 SIGSEGV。 */
    if (*fmt == '{') {
      if (strncmp(fmt, "{public}", 8) == 0) {
        fmt += 8;
      } else if (strncmp(fmt, "{private}", 9) == 0) {
        fmt += 9;
      } else if (ohos_hilog_privacy) {
        const char *close_brace = strchr(fmt, '}');
        if (close_brace && (close_brace - fmt) <= 16) {
          fmt = close_brace + 1;
        }
      }
    }

    while (*fmt && strchr("-+ #0'", *fmt) && si < 40) spec[si++] = *fmt++;
    int width = 0, prec = 0, has_w = 0, has_p = 0, has_p_lit = 0, prec_lit = 0;
    if (*fmt == '*') {
      width = (int)va_next_gr(v);
      has_w = 1;
      spec[si++] = '*';
      fmt++;
    } else {
      while (*fmt >= '0' && *fmt <= '9' && si < 48) spec[si++] = *fmt++;
    }
    if (*fmt == '.') {
      spec[si++] = *fmt++;
      if (*fmt == '*') {
        prec = (int)va_next_gr(v);
        has_p = 1;
        spec[si++] = '*';
        fmt++;
      } else {
        has_p_lit = 1;
        prec_lit = 0;
        while (*fmt >= '0' && *fmt <= '9' && si < 54) {
          if (prec_lit < 100000000) prec_lit = prec_lit * 10 + (*fmt - '0');
          spec[si++] = *fmt++;
        }
      }
    }
    int is_long = 0, is_L = 0;
    while (*fmt && strchr("hlqjztL", *fmt) && si < 60) {
      if (*fmt == 'l' || *fmt == 'q' || *fmt == 'j' || *fmt == 'z' || *fmt == 't') is_long = 1;
      if (*fmt == 'L') is_L = 1;
      spec[si++] = *fmt++;
    }
    char conv = *fmt ? *fmt++ : 0;
    if (!conv) break;
    spec[si++] = conv;
    spec[si] = 0;

#define DO_SNPRINTF(val)                                                          \
  (has_w && has_p ? snprintf(tmp, sizeof tmp, spec, width, prec, (val))           \
   : has_w        ? snprintf(tmp, sizeof tmp, spec, width, (val))                 \
   : has_p        ? snprintf(tmp, sizeof tmp, spec, prec, (val))                  \
                  : snprintf(tmp, sizeof tmp, spec, (val)))

    int w = 0;
    switch (conv) {
      case '%':
        OHOS_EMIT("%", 1);
        continue;
      case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': case 'p': {
        uint64_t x = va_next_gr(v);
        if (conv == 'p') w = DO_SNPRINTF((void *)(uintptr_t)x);
        else if (is_long) w = DO_SNPRINTF((long)x);
        else w = DO_SNPRINTF((int)x);
        if (w > 0) OHOS_EMIT(tmp, (size_t)(w < (int)sizeof tmp ? w : (int)sizeof tmp - 1));
        break;
      }
      case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
        double d = 0.0;
        if (is_L) {
          if (v->vr_offs < 0) {
            d = *(double *)(v->vr_top + v->vr_offs);
            v->vr_offs += 16;
          } else {
            v->stack = (char *)(((uintptr_t)v->stack + 15u) & ~(uintptr_t)15u) + 16;
          }
          spec[si - 2] = conv;
          spec[si - 1] = 0;
        } else {
          d = va_next_fp(v);
        }
        w = DO_SNPRINTF(d);
        if (w > 0) OHOS_EMIT(tmp, (size_t)(w < (int)sizeof tmp ? w : (int)sizeof tmp - 1));
        break;
      }
      case 'c': {
        int ch = (int)va_next_gr(v);
        w = DO_SNPRINTF(ch);
        if (w > 0) OHOS_EMIT(tmp, (size_t)(w < (int)sizeof tmp ? w : (int)sizeof tmp - 1));
        break;
      }
      case 's': {
        const char *s = (const char *)(uintptr_t)va_next_gr(v);
        int eff_has_p = (has_p && prec >= 0) || has_p_lit;
        size_t eff_p = has_p ? (prec >= 0 ? (size_t)prec : 0u) : (size_t)prec_lit;
        if (!s) s = "(null)";
        if (!has_w && !has_p && !has_p_lit && si == 2) {
          OHOS_EMIT(s, strlen(s));
        } else if (eff_has_p && eff_p == 0) {
          /* C11: 精度为 0 时绝不解引用 s */
          w = DO_SNPRINTF("");
          if (w > 0) OHOS_EMIT(tmp, (size_t)(w < (int)sizeof tmp ? w : (int)sizeof tmp - 1));
        } else {
          size_t slen = eff_has_p ? strnlen(s, eff_p) : strlen(s);
          if (slen < 256 && !has_w && !has_p) {
            w = DO_SNPRINTF(s);
            if (w > 0) OHOS_EMIT(tmp, (size_t)(w < (int)sizeof tmp ? w : (int)sizeof tmp - 1));
          } else {
            size_t need = slen + (size_t)(width > 0 ? width : 0) + 64;
            char *big = malloc(need);
            if (big) {
              int bw = has_w && has_p ? snprintf(big, need, spec, width, prec, s)
                       : has_w        ? snprintf(big, need, spec, width, s)
                       : has_p        ? snprintf(big, need, spec, prec, s)
                                      : snprintf(big, need, spec, s);
              if (bw > 0) OHOS_EMIT(big, (size_t)bw < need ? (size_t)bw : need - 1);
              free(big);
            }
          }
        }
        break;
      }
      case 'n': {
        int *p = (int *)(uintptr_t)va_next_gr(v);
        if (p) *p = (int)n;
        break;
      }
      default:
        OHOS_EMIT(spec, (size_t)si);
        break;
    }
  }
#undef DO_SNPRINTF
#undef OHOS_EMIT

  if (out && cap) out[n < cap ? n : cap - 1] = '\0';
  return (int)n;
}

static char *format_alloc(const char *fmt, OhosVaList *v, int *out_len) {
  OhosVaList copy = *v;
  int len = ohos_musl_format(NULL, 0, fmt, &copy, 0);
  if (len < 0) {
    *out_len = -1;
    return NULL;
  }
  char *buf = malloc((size_t)len + 1);
  if (!buf) {
    *out_len = -1;
    return NULL;
  }
  ohos_musl_format(buf, (size_t)len + 1, fmt, v, 0);
  *out_len = len;
  return buf;
}

#define OHOS_VA_THUNK(sym, nfixed, impl)                                                                \
  __asm__(".text\n.p2align 2\n_" #sym ":\n"                                                             \
          "  sub sp, sp, #288\n"                                                                        \
          "  stp x29, x30, [sp, #256]\n  add x29, sp, #256\n"                                           \
          "  stp x0, x1, [sp, #0]\n  stp x2, x3, [sp, #16]\n  stp x4, x5, [sp, #32]\n  stp x6, x7, [sp, #48]\n" \
          "  stp q0, q1, [sp, #64]\n  stp q2, q3, [sp, #96]\n  stp q4, q5, [sp, #128]\n  stp q6, q7, [sp, #160]\n" \
          "  add x9, sp, #288\n  str x9, [sp, #192]\n"                                                  \
          "  add x9, sp, #64\n  str x9, [sp, #200]\n"                                                   \
          "  add x9, sp, #192\n  str x9, [sp, #208]\n"                                                  \
          "  mov w9, #-(8-" #nfixed ")*8\n  str w9, [sp, #216]\n"                                       \
          "  mov w9, #-128\n  str w9, [sp, #220]\n"                                                     \
          "  add x" #nfixed ", sp, #192\n"                                                              \
          "  bl _" #impl "\n"                                                                           \
          "  ldp x29, x30, [sp, #256]\n  add sp, sp, #288\n  ret\n");                                   \
  extern void sym(void);

__attribute__((used)) int ohos_impl_snprintf(char *b, size_t n, const char *f, OhosVaList *v) {
  return ohos_musl_format(b, n, f, v, 0);
}
__attribute__((used)) int ohos_impl_sprintf(char *b, const char *f, OhosVaList *v) {
  return ohos_musl_format(b, (size_t)-1 >> 1, f, v, 0);
}
__attribute__((used)) int ohos_impl_fprintf(FILE *o, const char *f, OhosVaList *v) {
  int n = 0;
  char *s = format_alloc(f, v, &n);
  if (!s) return -1;
  size_t w = fwrite(s, 1, (size_t)n, o ? o : stdout);
  free(s);
  return w == (size_t)n ? n : -1;
}
__attribute__((used)) int ohos_impl_printf(const char *f, OhosVaList *v) {
  return ohos_impl_fprintf(stdout, f, v);
}
__attribute__((used)) int ohos_impl_dprintf(int fd, const char *f, OhosVaList *v) {
  int n = 0;
  char *s = format_alloc(f, v, &n);
  if (!s) return -1;
  ssize_t w = ohos_events_write(fd, s, (size_t)n);
  free(s);
  return w < 0 ? -1 : (int)w;
}
__attribute__((used)) int ohos_impl_asprintf(char **out, const char *f, OhosVaList *v) {
  int n = 0;
  *out = format_alloc(f, v, &n);
  return *out ? n : -1;
}

/* libboundscheck.so: snprintf_s(dst, destMax, count, fmt, ...) & sprintf_s(dst, destMax, fmt, ...) */
__attribute__((used)) int ohos_impl_snprintf_s(char *dst, size_t destMax, size_t count, const char *fmt, OhosVaList *v) {
  if (!dst || destMax == 0) return -1;
  size_t limit = (count + 1 < destMax) ? count + 1 : destMax;
  int r = ohos_musl_format(dst, limit, fmt, v, 0);
  if (r < 0) dst[0] = '\0';
  return r;
}
__attribute__((used)) int ohos_impl_sprintf_s(char *dst, size_t destMax, const char *fmt, OhosVaList *v) {
  if (!dst || destMax == 0) return -1;
  int r = ohos_musl_format(dst, destMax, fmt, v, 0);
  if (r < 0 || (size_t)r >= destMax) {
    dst[0] = '\0';
    return -1;
  }
  return r;
}

static int count_scan_args(const char *f) {
  int n = 0, max_pos = 0;
  while (f && (f = strchr(f, '%'))) {
    int num = 0, pos = 0, skip = 0;
    for (f++; *f && strchr("0123456789$*'hlLqjtzm", *f); f++) {
      if (*f >= '0' && *f <= '9') num = num > 99 ? num : num * 10 + (*f - '0');
      else if (*f == '$') { pos = num; num = 0; }
      else if (*f == '*') skip = 1;
    }
    if (!*f) break;
    if (*f == '[') {
      f += (f[1] == '^') ? 2 : 1;
      if (*f) f = strchr(f + 1, ']');
      if (!f || !*f) break;
    } else if (*f == '%') {
      skip = 1;
    }
    if (pos > 99) return -1;
    if (pos > max_pos) max_pos = pos;
    if (!skip && !pos) n++;
    if (*f) f++;
  }
  return max_pos ? max_pos + n : n;
}

static int run_scan(const char *s, FILE *in, const char *fmt, OhosVaList *v) {
  int n = count_scan_args(fmt);
  if (n < 0) {
    ohos_set_errno(EINVAL);
    return EOF;
  }
  void *stack_ptrs[32];
  void **ptrs = n > 32 ? malloc((size_t)n * sizeof(void *)) : stack_ptrs;
  if (!ptrs) {
    ohos_set_errno(ENOMEM);
    return EOF;
  }
  for (int i = 0; i < n; i++) ptrs[i] = (void *)(uintptr_t)va_next_gr(v);
  /* Apple ARM64 va_list 就是指向 8 字节参数槽数组的 char * */
  int r = in ? vfscanf(in, fmt, (va_list)(void *)ptrs) : vsscanf(s, fmt, (va_list)(void *)ptrs);
  if (ptrs != stack_ptrs) free(ptrs);
  return r;
}

__attribute__((used)) int ohos_impl_sscanf(const char *s, const char *f, OhosVaList *v) { return run_scan(s, NULL, f, v); }
__attribute__((used)) int ohos_impl_fscanf(FILE *in, const char *f, OhosVaList *v) { return run_scan(NULL, in, f, v); }
__attribute__((used)) int ohos_impl_scanf(const char *f, OhosVaList *v) { return run_scan(NULL, stdin, f, v); }

__attribute__((used)) int ohos_impl_swprintf(wchar_t *out, size_t cap, const wchar_t *wfmt, OhosVaList *v) {
  size_t flen = wcslen(wfmt);
  char *fmt = malloc(flen * 4 + 1);
  if (!fmt) return -1;
  size_t fi = 0;
  for (size_t i = 0; i < flen; i++) fmt[fi++] = (wfmt[i] < 128) ? (char)wfmt[i] : '?';
  fmt[fi] = '\0';
  int n = 0;
  char *text = format_alloc(fmt, v, &n);
  free(fmt);
  if (!text) return -1;
  if (cap) {
    size_t k = (size_t)n < cap - 1 ? (size_t)n : cap - 1;
    for (size_t i = 0; i < k; i++) out[i] = (unsigned char)text[i];
    out[k] = 0;
  }
  free(text);
  return (size_t)n < cap ? n : -1;
}

__attribute__((used)) void ohos_impl_syslog(int prio, const char *f, OhosVaList *v) {
  (void)prio;
  char buf[1024];
  ohos_musl_format(buf, sizeof buf, f, v, 0);
  ohos_hilog_emit(4, 0, "syslog", buf);
}
__attribute__((used)) int ohos_impl_gzprintf(void *file, const char *f, OhosVaList *v) {
  static int (*real_gzwrite)(void *, const void *, unsigned);
  if (!real_gzwrite) {
    void *h = dlopen("/usr/lib/libz.1.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (h) real_gzwrite = (int (*)(void *, const void *, unsigned))dlsym(h, "gzwrite");
  }
  int n = 0;
  char *s = format_alloc(f, v, &n);
  int r = (s && real_gzwrite) ? (n ? real_gzwrite(file, s, (unsigned)n) : 0) : -2;
  free(s);
  return r;
}

OHOS_VA_THUNK(ohos_snprintf_thunk, 3, ohos_impl_snprintf)
OHOS_VA_THUNK(ohos_sprintf_thunk, 2, ohos_impl_sprintf)
OHOS_VA_THUNK(ohos_fprintf_thunk, 2, ohos_impl_fprintf)
OHOS_VA_THUNK(ohos_printf_thunk, 1, ohos_impl_printf)
OHOS_VA_THUNK(ohos_dprintf_thunk, 2, ohos_impl_dprintf)
OHOS_VA_THUNK(ohos_asprintf_thunk, 2, ohos_impl_asprintf)
OHOS_VA_THUNK(ohos_sscanf_thunk, 2, ohos_impl_sscanf)
OHOS_VA_THUNK(ohos_fscanf_thunk, 2, ohos_impl_fscanf)
OHOS_VA_THUNK(ohos_scanf_thunk, 1, ohos_impl_scanf)
OHOS_VA_THUNK(ohos_swprintf_thunk, 3, ohos_impl_swprintf)
OHOS_VA_THUNK(ohos_snprintf_s_thunk, 4, ohos_impl_snprintf_s)
OHOS_VA_THUNK(ohos_sprintf_s_thunk, 3, ohos_impl_sprintf_s)
OHOS_VA_THUNK(ohos_syslog_thunk, 2, ohos_impl_syslog)
OHOS_VA_THUNK(ohos_gzprintf_thunk, 2, ohos_impl_gzprintf)

static void s_vsyslog(int prio, const char *f, OhosVaList *v) { OhosVaList c = *v; ohos_impl_syslog(prio, f, &c); }
static void s_openlog(const char *ident, int opt, int fac) { (void)ident; (void)opt; (void)fac; }
static void s_closelog(void) {}

static int s_vsnprintf(char *b, size_t n, const char *f, OhosVaList *v) { OhosVaList c = *v; return ohos_musl_format(b, n, f, &c, 0); }
static int s_vsprintf(char *b, const char *f, OhosVaList *v) { OhosVaList c = *v; return ohos_musl_format(b, (size_t)-1 >> 1, f, &c, 0); }
static int s_vfprintf(FILE *o, const char *f, OhosVaList *v) { OhosVaList c = *v; return ohos_impl_fprintf(o, f, &c); }
static int s_vprintf(const char *f, OhosVaList *v) { OhosVaList c = *v; return ohos_impl_fprintf(stdout, f, &c); }
static int s_vdprintf(int fd, const char *f, OhosVaList *v) { OhosVaList c = *v; return ohos_impl_dprintf(fd, f, &c); }
static int s_vasprintf(char **out, const char *f, OhosVaList *v) { OhosVaList c = *v; return ohos_impl_asprintf(out, f, &c); }
static int s_vsscanf(const char *s, const char *f, OhosVaList *v) { OhosVaList c = *v; return ohos_impl_sscanf(s, f, &c); }
static int s_vfscanf(FILE *in, const char *f, OhosVaList *v) { OhosVaList c = *v; return ohos_impl_fscanf(in, f, &c); }
static int s_vscanf(const char *f, OhosVaList *v) { OhosVaList c = *v; return ohos_impl_scanf(f, &c); }
static int s_vswprintf(wchar_t *o, size_t n, const wchar_t *f, OhosVaList *v) { OhosVaList c = *v; return ohos_impl_swprintf(o, n, f, &c); }
static int s_vsnprintf_s(char *d, size_t dm, size_t cnt, const char *f, OhosVaList *v) { OhosVaList c = *v; return ohos_impl_snprintf_s(d, dm, cnt, f, &c); }
static int s_vsprintf_s(char *d, size_t dm, const char *f, OhosVaList *v) { OhosVaList c = *v; return ohos_impl_sprintf_s(d, dm, f, &c); }

/* --------------------------------------------------------------------------
 * 4. OHOS musl pthread 与信号量适配（严格对齐 musl aarch64 结构体尺寸！）
 *    pthread_mutexattr_t / pthread_condattr_t / pthread_barrierattr_t 均为 4B!
 * -------------------------------------------------------------------------- */
typedef struct { _Atomic(void *) host; } HostShell;
static inline HostShell *shell_of(void *obj) { return (HostShell *)(((uintptr_t)obj + 7u) & ~(uintptr_t)7u); }
static inline int is_unboxed(void *p) { return (uintptr_t)p < 0x100000u; }

static pthread_mutex_t *ensure_mutex(void *m) {
  HostShell *s = shell_of(m);
  void *h = atomic_load(&s->host);
  if (!is_unboxed(h)) return (pthread_mutex_t *)h;
  pthread_mutex_t *n = malloc(sizeof *n);
  pthread_mutexattr_t a;
  pthread_mutexattr_init(&a);
  /* musl mutex 类型在第一个 int 低 2 位: 0 NORMAL, 1 RECURSIVE, 2 ERRORCHECK */
  int kind = (*(int *)m) & 3;
  pthread_mutexattr_settype(&a, kind == 1 ? PTHREAD_MUTEX_RECURSIVE : kind == 2 ? PTHREAD_MUTEX_ERRORCHECK : PTHREAD_MUTEX_NORMAL);
  pthread_mutex_init(n, &a);
  pthread_mutexattr_destroy(&a);
  if (atomic_compare_exchange_strong(&s->host, &h, n)) return n;
  pthread_mutex_destroy(n);
  free(n);
  return (pthread_mutex_t *)atomic_load(&s->host);
}

/* musl pthread_mutexattr_t = struct { unsigned __attr; } (4 bytes!) */
static int s_mutexattr_init(uint32_t *a) { *a = 0; return 0; }
static int s_mutexattr_destroy(uint32_t *a) { (void)a; return 0; }
static int s_mutexattr_settype(uint32_t *a, int t) { *a = (*a & ~3u) | ((uint32_t)t & 3u); return 0; }
static int s_mutexattr_gettype(const uint32_t *a, int *t) { *t = (int)(*a & 3u); return 0; }
static int s_mutexattr_setpshared(uint32_t *a, int p) { (void)a; (void)p; return 0; }
static int s_mutexattr_setprotocol(uint32_t *a, int p) { (void)a; (void)p; return 0; }

static int s_mutex_init(void *m, const uint32_t *attr) {
  pthread_mutex_t *n = malloc(sizeof *n);
  pthread_mutexattr_t a;
  pthread_mutexattr_init(&a);
  int t = attr ? (int)(*attr & 3u) : 0;
  pthread_mutexattr_settype(&a, t == 1 ? PTHREAD_MUTEX_RECURSIVE : t == 2 ? PTHREAD_MUTEX_ERRORCHECK : PTHREAD_MUTEX_NORMAL);
  int r = pthread_mutex_init(n, &a);
  pthread_mutexattr_destroy(&a);
  atomic_store(&shell_of(m)->host, n);
  return ohos_errno_to_linux(r);
}
static int s_mutex_destroy(void *m) {
  void *h = atomic_exchange(&shell_of(m)->host, NULL);
  if (!is_unboxed(h)) {
    pthread_mutex_destroy((pthread_mutex_t *)h);
    free(h);
  }
  return 0;
}
static int s_mutex_lock(void *m) { return ohos_errno_to_linux(pthread_mutex_lock(ensure_mutex(m))); }
static int s_mutex_trylock(void *m) { return ohos_errno_to_linux(pthread_mutex_trylock(ensure_mutex(m))); }
static int s_mutex_unlock(void *m) { return ohos_errno_to_linux(pthread_mutex_unlock(ensure_mutex(m))); }
static int s_mutex_timedlock(void *m, const struct timespec *abstime) {
  pthread_mutex_t *hm = ensure_mutex(m);
  int r = pthread_mutex_trylock(hm);
  if (r == 0) return 0;
  if (!abstime) return ohos_errno_to_linux(EINVAL);
  for (;;) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    if (now.tv_sec > abstime->tv_sec ||
        (now.tv_sec == abstime->tv_sec && now.tv_nsec >= abstime->tv_nsec)) {
      return ohos_errno_to_linux(ETIMEDOUT);
    }
    struct timespec slp = {0, 1000000L}; /* 1ms 轮询步长 */
    nanosleep(&slp, NULL);
    r = pthread_mutex_trylock(hm);
    if (r == 0) return 0;
    if (r != EBUSY) return ohos_errno_to_linux(r);
  }
}

typedef struct {
  _Atomic(void *) host;
  _Atomic int clock;
} CondShell;

static pthread_cond_t *ensure_cond(void *c) {
  HostShell *s = shell_of(c);
  void *h = atomic_load(&s->host);
  if (!is_unboxed(h)) return (pthread_cond_t *)h;
  pthread_cond_t *n = malloc(sizeof *n);
  pthread_cond_init(n, NULL);
  if (atomic_compare_exchange_strong(&s->host, &h, n)) return n;
  pthread_cond_destroy(n);
  free(n);
  return (pthread_cond_t *)atomic_load(&s->host);
}

/* musl pthread_condattr_t = struct { unsigned __attr; } (4 bytes!) */
static int s_condattr_init(uint32_t *a) { *a = 0; return 0; }
static int s_condattr_destroy(uint32_t *a) { (void)a; return 0; }
static int s_condattr_setclock(uint32_t *a, int clk) { *a = (uint32_t)clk; return 0; }
static int s_condattr_getclock(const uint32_t *a, int *clk) { *clk = (int)*a; return 0; }

static int s_cond_init(void *c, const uint32_t *attr) {
  pthread_cond_t *n = malloc(sizeof *n);
  pthread_cond_init(n, NULL);
  CondShell *cs = (CondShell *)shell_of(c);
  atomic_store(&cs->clock, attr ? (int)*attr : 0);
  atomic_store(&cs->host, n);
  return 0;
}
static int s_cond_destroy(void *c) {
  void *h = atomic_exchange(&shell_of(c)->host, NULL);
  if (!is_unboxed(h)) {
    pthread_cond_destroy((pthread_cond_t *)h);
    free(h);
  }
  return 0;
}
static int s_cond_signal(void *c) { return ohos_errno_to_linux(pthread_cond_signal(ensure_cond(c))); }
static int s_cond_broadcast(void *c) { return ohos_errno_to_linux(pthread_cond_broadcast(ensure_cond(c))); }
static int s_cond_wait(void *c, void *m) { return ohos_errno_to_linux(pthread_cond_wait(ensure_cond(c), ensure_mutex(m))); }

static int s_clock_gettime(int id, struct timespec *t);

static int cond_timedwait_clk(void *c, void *m, int clk, const struct timespec *t) {
  if (clk == 0) return ohos_errno_to_linux(pthread_cond_timedwait(ensure_cond(c), ensure_mutex(m), t));
  struct timespec now, rel;
  s_clock_gettime(clk, &now);
  rel.tv_sec = t->tv_sec - now.tv_sec;
  rel.tv_nsec = t->tv_nsec - now.tv_nsec;
  if (rel.tv_nsec < 0) {
    rel.tv_nsec += 1000000000L;
    rel.tv_sec--;
  }
  if (rel.tv_sec < 0) return ohos_errno_to_linux(ETIMEDOUT);
  return ohos_errno_to_linux(pthread_cond_timedwait_relative_np(ensure_cond(c), ensure_mutex(m), &rel));
}

static int s_cond_timedwait(void *c, void *m, const struct timespec *t) {
  ensure_cond(c);
  CondShell *cs = (CondShell *)shell_of(c);
  return cond_timedwait_clk(c, m, atomic_load(&cs->clock), t);
}
static int s_cond_clockwait(void *c, void *m, int clk, const struct timespec *t) {
  return cond_timedwait_clk(c, m, clk, t);
}
static int s_pthread_atfork(void (*p)(void), void (*pa)(void), void (*ch)(void)) { (void)p; (void)pa; (void)ch; return 0; }
static int s_sched_setaffinity(int pid, size_t sz, const void *set) { (void)pid; (void)sz; (void)set; return 0; }
static int s_sched_getaffinity(int pid, size_t sz, unsigned char *set) {
  (void)pid;
  if (!set || !sz) { ohos_set_errno(EINVAL); return -1; }
  memset(set, 0, sz);
  long n = sysconf(_SC_NPROCESSORS_ONLN);
  for (long i = 0; i < n && i < (long)sz * 8; i++) set[i / 8] |= (unsigned char)(1u << (i % 8));
  return 0;
}
static int s_sched_cpucount(size_t sz, const unsigned char *set) {
  int cnt = 0;
  for (size_t i = 0; i < sz; i++) cnt += __builtin_popcount(set[i]);
  return cnt;
}
static int s_sched_getcpu(void) {
  size_t cpu = 0;
  return pthread_cpu_number_np(&cpu) == 0 ? (int)cpu : 0;
}
static int s_nice(int inc) { (void)inc; return 0; }
static void *s_memalign(size_t align, size_t size) {
  if (align < sizeof(void *)) align = sizeof(void *);
  void *p = NULL;
  return posix_memalign(&p, align, size) == 0 ? p : NULL;
}
static int s_fegetround(void) {
  int r = fegetround();
  return r == FE_UPWARD ? 1 : r == FE_DOWNWARD ? 2 : r == FE_TOWARDZERO ? 3 : 0;
}
static int s_fesetround(int a) {
  static const int map[4] = {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO};
  return (a >= 0 && a < 4) ? fesetround(map[a]) : -1;
}
/* --------------------------------------------------------------------------
 * 信号集、sigaction、sigprocmask/pthread_sigmask 精确 Linux musl <-> Darwin 桥接
 * （特别支撑 OpenSSL/BoringSSL/Tongsuo OPENSSL_cpuid_setup 的 SIGILL+sigsetjmp 硬件指令探针）
 * -------------------------------------------------------------------------- */
typedef struct {
  void *handler;
  uint64_t sa_mask[16];
  int sa_flags;
  int _pad;
  void (*sa_restorer)(void);
} MuslSigaction;
_Static_assert(sizeof(MuslSigaction) == 152, "musl aarch64 struct sigaction size");
_Static_assert(offsetof(MuslSigaction, sa_mask) == 8, "musl sa_mask offset");
_Static_assert(offsetof(MuslSigaction, sa_flags) == 136, "musl sa_flags offset");

typedef struct {
  int si_signo;
  int si_errno;
  int si_code;
  int _pad;
  void *si_addr;
  uint8_t _rest[128 - 24];
} LinuxSiginfo;
_Static_assert(sizeof(LinuxSiginfo) == 128, "linux siginfo_t size");

/* Linux aarch64 信号号 <-> Darwin arm64 信号号 */
static int linux_sig_to_darwin(int lsig) {
  switch (lsig) {
    case 1:  return SIGHUP;
    case 2:  return SIGINT;
    case 3:  return SIGQUIT;
    case 4:  return SIGILL;
    case 5:  return SIGTRAP;
    case 6:  return SIGABRT;
    case 7:  return SIGBUS;   /* Linux 7 -> Darwin 10 */
    case 8:  return SIGFPE;
    case 9:  return SIGKILL;
    case 10: return SIGUSR1;  /* Linux 10 -> Darwin 30 */
    case 11: return SIGSEGV;
    case 12: return SIGUSR2;  /* Linux 12 -> Darwin 31 */
    case 13: return SIGPIPE;
    case 14: return SIGALRM;
    case 15: return SIGTERM;
    case 17: return SIGCHLD;  /* Linux 17 -> Darwin 20 */
    case 18: return SIGCONT;  /* Linux 18 -> Darwin 19 */
    case 19: return SIGSTOP;  /* Linux 19 -> Darwin 17 */
    case 20: return SIGTSTP;  /* Linux 20 -> Darwin 18 */
    case 21: return SIGTTIN;
    case 22: return SIGTTOU;
    case 23: return SIGURG;   /* Linux 23 -> Darwin 16 */
    case 24: return SIGXCPU;
    case 25: return SIGXFSZ;
    case 26: return SIGVTALRM;
    case 27: return SIGPROF;
    case 28: return SIGWINCH;
    case 29: return SIGIO;    /* Linux 29 -> Darwin 23 */
    case 31: return SIGSYS;   /* Linux 31 -> Darwin 12 */
    default: return -1;
  }
}

static int darwin_sig_to_linux(int dsig) {
  switch (dsig) {
    case SIGHUP:    return 1;
    case SIGINT:    return 2;
    case SIGQUIT:   return 3;
    case SIGILL:    return 4;
    case SIGTRAP:   return 5;
    case SIGABRT:   return 6;
    case SIGBUS:    return 7;
    case SIGFPE:    return 8;
    case SIGKILL:   return 9;
    case SIGUSR1:   return 10;
    case SIGSEGV:   return 11;
    case SIGUSR2:   return 12;
    case SIGPIPE:   return 13;
    case SIGALRM:   return 14;
    case SIGTERM:   return 15;
    case SIGCHLD:   return 17;
    case SIGCONT:   return 18;
    case SIGSTOP:   return 19;
    case SIGTSTP:   return 20;
    case SIGTTIN:   return 21;
    case SIGTTOU:   return 22;
    case SIGURG:    return 23;
    case SIGXCPU:   return 24;
    case SIGXFSZ:   return 25;
    case SIGVTALRM: return 26;
    case SIGPROF:   return 27;
    case SIGWINCH:  return 28;
    case SIGIO:     return 29;
    case SIGSYS:    return 31;
    default:        return dsig;
  }
}

static sigset_t linux_sigset_to_darwin(const uint64_t *lset) {
  sigset_t dset = 0;
  if (!lset) return 0;
  for (int lsig = 1; lsig <= 31; lsig++) {
    if (lset[0] & (1ULL << (lsig - 1))) {
      int dsig = linux_sig_to_darwin(lsig);
      if (dsig > 0 && dsig < 32) sigaddset(&dset, dsig);
    }
  }
  return dset;
}

static void darwin_sigset_to_linux(sigset_t dset, uint64_t *lset) {
  if (!lset) return;
  memset(lset, 0, 128);
  for (int dsig = 1; dsig < 32; dsig++) {
    if (sigismember(&dset, dsig)) {
      int lsig = darwin_sig_to_linux(dsig);
      if (lsig >= 1 && lsig <= 64) lset[0] |= (1ULL << (lsig - 1));
    }
  }
}

/* Linux musl SA_* 常量（aarch64-linux-ohos/bits/signal.h） */
#define L_SA_NOCLDSTOP 1
#define L_SA_NOCLDWAIT 2
#define L_SA_SIGINFO   4
#define L_SA_ONSTACK   0x08000000
#define L_SA_RESTART   0x10000000
#define L_SA_NODEFER   0x40000000
#define L_SA_RESETHAND ((int)0x80000000u)

static int linux_saflags_to_darwin(int lf) {
  int df = 0;
  if (lf & L_SA_NOCLDSTOP) df |= SA_NOCLDSTOP;
  if (lf & L_SA_NOCLDWAIT) df |= SA_NOCLDWAIT;
  if (lf & L_SA_SIGINFO)   df |= SA_SIGINFO;
  if (lf & L_SA_ONSTACK)   df |= SA_ONSTACK;
  if (lf & L_SA_RESTART)   df |= SA_RESTART;
  if (lf & L_SA_NODEFER)   df |= SA_NODEFER;
  if (lf & L_SA_RESETHAND) df |= SA_RESETHAND;
  return df;
}

static int darwin_saflags_to_linux(int df) {
  int lf = 0;
  if (df & SA_NOCLDSTOP) lf |= L_SA_NOCLDSTOP;
  if (df & SA_NOCLDWAIT) lf |= L_SA_NOCLDWAIT;
  if (df & SA_SIGINFO)   lf |= L_SA_SIGINFO;
  if (df & SA_ONSTACK)   lf |= L_SA_ONSTACK;
  if (df & SA_RESTART)   lf |= L_SA_RESTART;
  if (df & SA_NODEFER)   lf |= L_SA_NODEFER;
  if (df & SA_RESETHAND) lf |= L_SA_RESETHAND;
  return lf;
}

/* 允许真实下发至 Darwin 内核的安全信号（避免 ELF crashpad 覆写宿主 SIGSEGV/SIGBUS/SIGABRT/SIGTRAP） */
static int sig_safe_for_host_install(int lsig) {
  switch (lsig) {
    case 4:  /* SIGILL - OpenSSL/Tongsuo/BoringSSL/FFmpeg CPUID 探针必需！ */
    case 8:  /* SIGFPE */
    case 10: /* SIGUSR1 */
    case 12: /* SIGUSR2 */
    case 13: /* SIGPIPE */
    case 14: /* SIGALRM */
    case 17: /* SIGCHLD */
    case 18: /* SIGCONT */
    case 23: /* SIGURG */
    case 26: /* SIGVTALRM */
    case 27: /* SIGPROF */
    case 28: /* SIGWINCH */
    case 29: /* SIGIO */
    case 31: /* SIGSYS */
      return 1;
    default:
      return 0;
  }
}

static MuslSigaction g_elf_sigact[65];
static _Atomic int g_elf_sigact_set[65];

/* Linux aarch64 ucontext_t 精确 ABI (与微信 libflutter.so Dart Profiler SIGPROF 对齐):
 * +0x00 uc_flags, +0x08 uc_link, +0x10 uc_stack(24B), +0x28 uc_sigmask(128B), +0xa8 pad(8B),
 * +0xb0 fault_address, +0xb8 regs[31] (regs[15]=+0x130, regs[29]=+0x1a0), +0x1b0 sp, +0x1b8 pc, +0x1c0 pstate */
typedef struct {
  uint64_t uc_flags;
  void *uc_link;
  void *ss_sp;
  int32_t ss_flags;
  int32_t _ss_pad;
  size_t ss_size;
  uint64_t uc_sigmask[16];
  uint64_t _align_pad;
  uint64_t fault_address;
  uint64_t regs[31];
  uint64_t sp;
  uint64_t pc;
  uint64_t pstate;
  uint8_t reserved[256];
} LinuxAarch64Ucontext;

_Static_assert(offsetof(LinuxAarch64Ucontext, regs) + 15 * 8 == 0x130, "Linux ucontext regs[15] != 0x130");
_Static_assert(offsetof(LinuxAarch64Ucontext, regs) + 29 * 8 == 0x1a0, "Linux ucontext regs[29] != 0x1a0");
_Static_assert(offsetof(LinuxAarch64Ucontext, sp) == 0x1b0, "Linux ucontext sp != 0x1b0");
_Static_assert(offsetof(LinuxAarch64Ucontext, pc) == 0x1b8, "Linux ucontext pc != 0x1b8");

static void ohos_sig_trampoline(int dsig, siginfo_t *di, void *uctx) {
  int lsig = darwin_sig_to_linux(dsig);
  if (lsig < 1 || lsig > 64) return;
  void *fn = g_elf_sigact[lsig].handler;
  int flags = g_elf_sigact[lsig].sa_flags;
  if (!fn || fn == (void *)SIG_DFL || fn == (void *)SIG_IGN) return;
  if (flags & L_SA_RESETHAND) g_elf_sigact[lsig].handler = (void *)SIG_DFL;
  if (flags & L_SA_SIGINFO) {
    LinuxSiginfo lsi;
    memset(&lsi, 0, sizeof lsi);
    lsi.si_signo = lsig;
    if (di) {
      lsi.si_errno = ohos_errno_to_linux(di->si_errno);
      lsi.si_code = di->si_code;
      lsi.si_addr = di->si_addr;
    }
    LinuxAarch64Ucontext luc;
    memset(&luc, 0, sizeof luc);
    ucontext_t *duc = (ucontext_t *)uctx;
#ifdef __aarch64__
    if (duc && duc->uc_mcontext) {
      luc.fault_address = (uint64_t)(uintptr_t)(di ? di->si_addr : NULL);
      for (int i = 0; i < 29; i++) luc.regs[i] = duc->uc_mcontext->__ss.__x[i];
      luc.regs[29] = duc->uc_mcontext->__ss.__fp;
      luc.regs[30] = duc->uc_mcontext->__ss.__lr;
      luc.sp = duc->uc_mcontext->__ss.__sp;
      luc.pc = duc->uc_mcontext->__ss.__pc;
      luc.pstate = duc->uc_mcontext->__ss.__cpsr;
    }
#endif
    ((void (*)(int, void *, void *))fn)(lsig, &lsi, &luc);
#ifdef __aarch64__
    if (duc && duc->uc_mcontext) {
      for (int i = 0; i < 29; i++) duc->uc_mcontext->__ss.__x[i] = luc.regs[i];
      duc->uc_mcontext->__ss.__fp = luc.regs[29];
      duc->uc_mcontext->__ss.__lr = luc.regs[30];
      duc->uc_mcontext->__ss.__sp = luc.sp;
      duc->uc_mcontext->__ss.__pc = luc.pc;
    }
#endif
  } else {
    ((void (*)(int))fn)(lsig);
  }
}

static int s_sigemptyset(uint64_t *set) { if (set) memset(set, 0, 128); return 0; }
static int s_sigfillset(uint64_t *set) { if (set) memset(set, 0xff, 128); return 0; }
static int s_sigaddset(uint64_t *set, int sig) {
  if (!set || sig < 1 || sig > 1024) return -1;
  set[(sig - 1) / 64] |= 1ULL << ((sig - 1) % 64);
  return 0;
}
static int s_sigdelset(uint64_t *set, int sig) {
  if (!set || sig < 1 || sig > 1024) return -1;
  set[(sig - 1) / 64] &= ~(1ULL << ((sig - 1) % 64));
  return 0;
}
static int s_sigismember(const uint64_t *set, int sig) {
  if (!set || sig < 1 || sig > 1024) return 0;
  return (set[(sig - 1) / 64] & (1ULL << ((sig - 1) % 64))) != 0;
}
static int s_sigaction(int sig, const void *act_v, void *oldact_v) {
  if (sig < 1 || sig > 64 || sig == 9 || sig == 19) {
    ohos_set_errno(EINVAL);
    return -1;
  }
  const MuslSigaction *act = (const MuslSigaction *)act_v;
  MuslSigaction *oldact = (MuslSigaction *)oldact_v;
  int dsig = linux_sig_to_darwin(sig);

  if (oldact) {
    memset(oldact, 0, sizeof *oldact);
    if (atomic_load(&g_elf_sigact_set[sig])) {
      *oldact = g_elf_sigact[sig];
    } else if (dsig > 0) {
      struct sigaction dold;
      if (sigaction(dsig, NULL, &dold) == 0) {
        oldact->handler = (dold.sa_flags & SA_SIGINFO) ? (void *)dold.sa_sigaction : (void *)dold.sa_handler;
        oldact->sa_flags = darwin_saflags_to_linux(dold.sa_flags);
        darwin_sigset_to_linux(dold.sa_mask, oldact->sa_mask);
      }
    }
  }

  if (!act) return 0;

  /* 先记录 ELF 侧原始动作（即使信号未下发内核，后续查询 oldact 仍保持一致） */
  MuslSigaction saved = *act;
  g_elf_sigact[sig] = saved;
  atomic_store(&g_elf_sigact_set[sig], 1);

  if (dsig > 0 && sig_safe_for_host_install(sig)) {
    struct sigaction dact;
    memset(&dact, 0, sizeof dact);
    dact.sa_mask = linux_sigset_to_darwin(act->sa_mask);
    if (act->handler == (void *)SIG_DFL || act->handler == (void *)SIG_IGN) {
      /* SIGPIPE 即使 ELF 请求恢复默认也维持 SIG_IGN，避免半关闭 socket 杀宿主 */
      dact.sa_handler = (sig == 13 && act->handler == (void *)SIG_DFL) ? SIG_IGN
                        : (void (*)(int))act->handler;
      dact.sa_flags = linux_saflags_to_darwin(act->sa_flags) & ~SA_SIGINFO;
    } else {
      dact.sa_sigaction = ohos_sig_trampoline;
      dact.sa_flags = linux_saflags_to_darwin(act->sa_flags) | SA_SIGINFO;
    }
    if (sigaction(dsig, &dact, NULL) != 0) {
      ohos_set_errno(errno);
      return -1;
    }
  }
  return 0;
}
static int s_add_special_signal_handler(int sig, const void *act_v) {
  (void)sig; (void)act_v;
  return 0;
}
static int s_remove_special_signal_handler(int sig, void *fn) {
  (void)sig; (void)fn;
  return 0;
}
static void s_remove_all_special_handler(int sig) { (void)sig; }
static void s_setlinebuf(FILE *fp) {
  if (fp) setvbuf(fp, NULL, _IOLBF, 0);
}
static void *s_signal(int sig, void *handler) {
  MuslSigaction act, old;
  memset(&act, 0, sizeof act);
  act.handler = handler;
  act.sa_flags = L_SA_RESTART;
  if (s_sigaction(sig, &act, &old) != 0) return (void *)SIG_ERR;
  return old.handler;
}
static int s_pthread_sigmask(int how, const void *set_v, void *old_v) {
  /* Linux aarch64: SIG_BLOCK=0, SIG_UNBLOCK=1, SIG_SETMASK=2
     Darwin arm64:  SIG_BLOCK=1, SIG_UNBLOCK=2, SIG_SETMASK=3 */
  int dhow = (how == 0) ? SIG_BLOCK : (how == 1) ? SIG_UNBLOCK : (how == 2) ? SIG_SETMASK : -1;
  if (set_v && dhow < 0) return ohos_errno_to_linux(EINVAL);
  sigset_t dset = set_v ? linux_sigset_to_darwin((const uint64_t *)set_v) : 0;
  sigset_t dold = 0;
  int r = pthread_sigmask(set_v ? dhow : SIG_SETMASK, set_v ? &dset : NULL, old_v ? &dold : NULL);
  if (r != 0) return ohos_errno_to_linux(r);
  if (old_v) darwin_sigset_to_linux(dold, (uint64_t *)old_v);
  return 0;
}
static int s_sigprocmask(int how, const void *set_v, void *old_v) {
  int r = s_pthread_sigmask(how, set_v, old_v);
  if (r != 0) { ohos_set_errno(ohos_errno_to_host(r)); return -1; }
  return 0;
}
static int exit_trace_on(void) {
  static int v = -1;
  if (v < 0) {
    const char *e = getenv("HAPSIM_EXIT_TRACE");
    v = (e && e[0] && e[0] != '0') ? 1 : 0;
  }
  return v;
}
#include <sys/ucontext.h>
static void exit_trace_sig_handler(int sig, siginfo_t *si, void *uctx) {
  ucontext_t *uc = (ucontext_t *)uctx;
  uint64_t pc = 0, lr = 0, sp = 0;
#ifdef __aarch64__
  if (uc && uc->uc_mcontext) {
    pc = uc->uc_mcontext->__ss.__pc;
    lr = uc->uc_mcontext->__ss.__lr;
    sp = uc->uc_mcontext->__ss.__sp;
  }
#endif
  OhosElfModule *pm = ohos_elf_module_for_addr((const void *)(uintptr_t)pc);
  OhosElfModule *lm = ohos_elf_module_for_addr((const void *)(uintptr_t)lr);
  char buf[512];
  uint32_t insn = 0;
  if (sig == SIGILL && pc >= 0x10000ULL && (pc & 3ULL) == 0) {
    insn = *(const volatile uint32_t *)(uintptr_t)pc;
  }
  int n = snprintf(buf, sizeof buf,
                   "[hapsim-sig] sig=%d code=%d addr=%p pc=0x%llx(%s+0x%llx insn=0x%08x) lr=0x%llx(%s+0x%llx) sp=0x%llx\n",
                   sig, si ? si->si_code : 0, si ? si->si_addr : NULL,
                   (unsigned long long)pc, pm ? (pm->soname[0] ? pm->soname : pm->name) : "?",
                   pm ? (unsigned long long)(pc - (uint64_t)pm->base) : 0ULL, insn,
                   (unsigned long long)lr, lm ? (lm->soname[0] ? lm->soname : lm->name) : "?",
                   lm ? (unsigned long long)(lr - (uint64_t)lm->base) : 0ULL,
                   (unsigned long long)sp);
  if (n > 0) (void)write(2, buf, (size_t)n);
  void *bt[16];
  int bn = backtrace(bt, 16);
  for (int i = 0; i < bn; i++) {
    uintptr_t a = (uintptr_t)bt[i];
    OhosElfModule *bm = ohos_elf_module_for_addr(bt[i]);
    Dl_info dli;
    const char *sym = NULL;
    if (!bm && dladdr(bt[i], &dli) && dli.dli_sname) sym = dli.dli_sname;
    int m = snprintf(buf, sizeof buf, "  [hapsim-bt #%d] 0x%llx (%s+0x%llx%s%s)\n", i,
                     (unsigned long long)a,
                     bm ? (bm->soname[0] ? bm->soname : bm->name) : (sym ? "host" : "?"),
                     bm ? (unsigned long long)(a - (uint64_t)bm->base) : 0ULL,
                     sym ? ":" : "", sym ? sym : "");
    if (m > 0) (void)write(2, buf, (size_t)m);
  }
  signal(sig, SIG_DFL);
  raise(sig);
}
static void subpage_wx_sig_handler(int sig, siginfo_t *si, void *uctx);
static struct sigaction g_subpage_prev_bus;
static struct sigaction g_subpage_prev_segv;

static void exit_trace_install_sigs(void) {
  static int installed = 0;
  if (!exit_trace_on() || installed) return;
  installed = 1;
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = exit_trace_sig_handler;
  sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
  int sigs[] = {SIGTRAP, SIGBUS, SIGSEGV, SIGILL, SIGABRT, SIGSYS};
  /* 注意：若 subpage_wx 已占顶层 SIGBUS/SIGSEGV，仅作为链式下层挂载，绝不抢走亚页 W^X 故障 */
  struct sigaction cur;
  for (size_t i = 0; i < sizeof(sigs)/sizeof(sigs[0]); i++) {
    if (sigaction(sigs[i], NULL, &cur) == 0 && cur.sa_sigaction == subpage_wx_sig_handler) {
      if (sigs[i] == SIGBUS) g_subpage_prev_bus = sa;
      else if (sigs[i] == SIGSEGV) g_subpage_prev_segv = sa;
    } else {
      sigaction(sigs[i], &sa, NULL);
    }
  }
}

static void exit_trace_bt(const char *tag, int arg1, int arg2) {
  if (!exit_trace_on()) return;
  void *lr = __builtin_return_address(0);
  fprintf(stderr, "[hapsim-exit] %s(%d, %d) lr=%p\n", tag, arg1, arg2, lr);
  fflush(stderr);
}
static void s_exit_tr(int code) {
  exit_trace_bt("exit", code, 0);
  exit(code);
}
static void s__exit_tr(int code) {
  exit_trace_bt("_exit", code, 0);
  _exit(code);
}
static void s_abort_tr(void) {
  exit_trace_bt("abort", 0, 0);
  abort();
}

static int s_raise(int sig) {
  exit_trace_bt("raise", sig, 0);
  int dsig = linux_sig_to_darwin(sig);
  if (dsig <= 0) { ohos_set_errno(EINVAL); return -1; }
  int r = raise(dsig);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_kill(pid_t pid, int sig) {
  if (sig != 0) exit_trace_bt("kill", (int)pid, sig);
  if (sig == 0) {
    int r = kill(pid, 0);
    if (r < 0) ohos_set_errno(errno);
    return r;
  }
  int dsig = linux_sig_to_darwin(sig);
  if (dsig <= 0) { ohos_set_errno(EINVAL); return -1; }
  int r = kill(pid, dsig);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_pthread_kill(pthread_t t, int sig) {
  if (sig == 0) return ohos_errno_to_linux(pthread_kill(t, 0));
  int dsig = linux_sig_to_darwin(sig);
  if (dsig <= 0) return 0;
  if (!sig_safe_for_host_install(sig)) return 0;
  return ohos_errno_to_linux(pthread_kill(t, dsig));
}
static int s_atexit(void (*fn)(void)) { (void)fn; return 0; }
static int s_posix_fadvise(int fd, off_t off, off_t len, int adv) { (void)fd; (void)off; (void)len; (void)adv; return 0; }
typedef struct { char *pw_name, *pw_passwd; uint32_t pw_uid, pw_gid; char *pw_gecos, *pw_dir, *pw_shell; } LinuxPasswd;
static LinuxPasswd g_fake_pw = {"u0_a10000", "x", 20010000, 20010000, "", "/data/storage/el2/base", "/system/bin/sh"};
static LinuxPasswd *s_getpwuid(uint32_t uid) { g_fake_pw.pw_uid = uid; g_fake_pw.pw_gid = uid; return &g_fake_pw; }
static LinuxPasswd *s_getpwnam(const char *name) { (void)name; return &g_fake_pw; }
static int s_getpwuid_r(uint32_t uid, LinuxPasswd *pwd, char *buf, size_t buflen, LinuxPasswd **result) {
  if (!pwd || !buf || buflen < 64) {
    if (result) *result = NULL;
    return ohos_errno_to_linux(ERANGE);
  }
  char *p = buf;
  size_t rem = buflen;
  const char *fields[5] = {"u0_a10000", "x", "", "/data/storage/el2/base", "/system/bin/sh"};
  char *ptrs[5];
  for (int i = 0; i < 5; i++) {
    size_t l = strlen(fields[i]) + 1;
    if (l > rem) {
      if (result) *result = NULL;
      return ohos_errno_to_linux(ERANGE);
    }
    memcpy(p, fields[i], l);
    ptrs[i] = p;
    p += l;
    rem -= l;
  }
  pwd->pw_name = ptrs[0];
  pwd->pw_passwd = ptrs[1];
  pwd->pw_uid = uid;
  pwd->pw_gid = uid;
  pwd->pw_gecos = ptrs[2];
  pwd->pw_dir = ptrs[3];
  pwd->pw_shell = ptrs[4];
  if (result) *result = pwd;
  return 0;
}
static int s_getpwnam_r(const char *name, LinuxPasswd *pwd, char *buf, size_t buflen, LinuxPasswd **result) {
  (void)name;
  return s_getpwuid_r(20010000, pwd, buf, buflen, result);
}
static FILE *s_popen(const char *cmd, const char *mode) {
  char clean[8] = "r";
  if (mode) {
    size_t j = 0;
    for (size_t i = 0; mode[i] && j < 7; i++) if (mode[i] != 'e') clean[j++] = mode[i];
    clean[j] = '\0';
  }
  return popen(cmd, clean);
}

/* rwlock (56B) */
static pthread_rwlock_t *ensure_rwlock(void *l) {
  HostShell *s = shell_of(l);
  void *h = atomic_load(&s->host);
  if (!is_unboxed(h)) return (pthread_rwlock_t *)h;
  pthread_rwlock_t *n = malloc(sizeof *n);
  pthread_rwlock_init(n, NULL);
  if (atomic_compare_exchange_strong(&s->host, &h, n)) return n;
  pthread_rwlock_destroy(n);
  free(n);
  return (pthread_rwlock_t *)atomic_load(&s->host);
}
static int s_rwlock_init(void *l, const void *a) { (void)a; atomic_store(&shell_of(l)->host, NULL); return 0; }
static int s_rwlock_destroy(void *l) {
  void *h = atomic_exchange(&shell_of(l)->host, NULL);
  if (!is_unboxed(h)) {
    pthread_rwlock_destroy((pthread_rwlock_t *)h);
    free(h);
  }
  return 0;
}
static int s_rwlock_rdlock(void *l) { return ohos_errno_to_linux(pthread_rwlock_rdlock(ensure_rwlock(l))); }
static int s_rwlock_wrlock(void *l) { return ohos_errno_to_linux(pthread_rwlock_wrlock(ensure_rwlock(l))); }
static int s_rwlock_tryrdlock(void *l) { return ohos_errno_to_linux(pthread_rwlock_tryrdlock(ensure_rwlock(l))); }
static int s_rwlock_trywrlock(void *l) { return ohos_errno_to_linux(pthread_rwlock_trywrlock(ensure_rwlock(l))); }
static int s_rwlock_unlock(void *l) { return ohos_errno_to_linux(pthread_rwlock_unlock(ensure_rwlock(l))); }

/* pthread_rwlockattr_t: musl aarch64 仅 8B (unsigned __attr[2])，macOS 为 24B，绝不可直接传宿主 API 踩栈 */
typedef struct { uint32_t attr[2]; } MuslRwlockAttr;
_Static_assert(sizeof(MuslRwlockAttr) == 8, "musl pthread_rwlockattr_t must be 8 bytes");
static int s_rwlockattr_init(void *a) {
  if (!a) return 22; /* EINVAL */
  memset(a, 0, sizeof(MuslRwlockAttr));
  return 0;
}
static int s_rwlockattr_destroy(void *a) { (void)a; return 0; }
static int s_rwlockattr_setpshared(void *a, int pshared) {
  if (!a || (pshared != 0 && pshared != 1)) return 22;
  ((MuslRwlockAttr *)a)->attr[0] = (uint32_t)pshared;
  return 0;
}
static int s_rwlockattr_getpshared(const void *a, int *pshared) {
  if (!a || !pshared) return 22;
  *pshared = (int)((const MuslRwlockAttr *)a)->attr[0];
  return 0;
}
static int s_rwlockattr_setkind_np(void *a, int pref) {
  if (!a) return 22;
  ((MuslRwlockAttr *)a)->attr[1] = (uint32_t)pref;
  return 0;
}
static int s_rwlockattr_getkind_np(const void *a, int *pref) {
  if (!a || !pref) return 22;
  *pref = (int)((const MuslRwlockAttr *)a)->attr[1];
  return 0;
}

/* pthread_once (4B int) */
static int s_pthread_once(_Atomic int *once, void (*fn)(void)) {
  int expect = 0;
  if (atomic_compare_exchange_strong(once, &expect, 1)) {
    fn();
    atomic_store(once, 2);
    return 0;
  }
  while (atomic_load(once) != 2) sched_yield();
  return 0;
}

/* pthread_key_t (musl: unsigned 4B, macOS: unsigned long 8B) */
static int s_key_create(uint32_t *k, void (*d)(void *)) {
  pthread_key_t hk;
  int r = pthread_key_create(&hk, d);
  if (!r) *k = (uint32_t)hk;
  return ohos_errno_to_linux(r);
}
static int s_key_delete(uint32_t k) { return ohos_errno_to_linux(pthread_key_delete((pthread_key_t)k)); }
static void *s_getspecific(uint32_t k) { return pthread_getspecific((pthread_key_t)k); }
static int s_setspecific(uint32_t k, const void *v) { return ohos_errno_to_linux(pthread_setspecific((pthread_key_t)k, v)); }

/* pthread_attr_t (musl 56B) */
typedef struct {
  int detach;
  size_t stack;
  void *base;
  size_t guard;
  int policy, priority;
} MuslAttr;
_Static_assert(sizeof(MuslAttr) <= 56, "MuslAttr must fit in 56B musl pthread_attr_t");

static int s_attr_init(MuslAttr *a) { memset(a, 0, sizeof *a); a->guard = 16384; return 0; }
static int s_attr_destroy(MuslAttr *a) { (void)a; return 0; }
static int s_attr_setdetachstate(MuslAttr *a, int d) { a->detach = d; return 0; }
static int s_attr_getdetachstate(const MuslAttr *a, int *d) { *d = a->detach; return 0; }
static int s_attr_setstacksize(MuslAttr *a, size_t s) { a->stack = s; return 0; }
static int s_attr_getstacksize(const MuslAttr *a, size_t *s) { *s = a->stack ? a->stack : (8u << 20); return 0; }
static int s_attr_setguardsize(MuslAttr *a, size_t s) { a->guard = s; return 0; }
static int s_attr_getguardsize(const MuslAttr *a, size_t *s) { *s = a->guard; return 0; }

typedef struct {
  void *(*fn)(void *);
  void *arg;
} OhosThreadStart;

static void *ohos_pthread_entry(void *raw) {
  OhosThreadStart *st = (OhosThreadStart *)raw;
  void *(*fn)(void *) = st->fn;
  void *arg = st->arg;
  free(st);
  if (ohos_raw_ready()) (void)ohos_raw_thread_pointer();
  return fn(arg);
}

static int s_pthread_create(pthread_t *t, const MuslAttr *a, void *(*fn)(void *), void *arg) {
  pthread_attr_t ha;
  pthread_attr_init(&ha);
  size_t st = (a && a->stack) ? a->stack : (8u << 20);
  if (st < (1u << 20)) st = (1u << 20);
  pthread_attr_setstacksize(&ha, (st + 16383u) & ~(size_t)16383u);
  if (a && a->detach) pthread_attr_setdetachstate(&ha, PTHREAD_CREATE_DETACHED);
  OhosThreadStart *wrap = (OhosThreadStart *)malloc(sizeof *wrap);
  int r;
  if (wrap) {
    wrap->fn = fn;
    wrap->arg = arg;
    r = pthread_create(t, &ha, ohos_pthread_entry, wrap);
    if (r != 0) free(wrap);
  } else {
    r = pthread_create(t, &ha, fn, arg);
  }
  pthread_attr_destroy(&ha);
  return ohos_errno_to_linux(r);
}
static int s_pthread_join(pthread_t t, void **res) { return ohos_errno_to_linux(pthread_join(t, res)); }
static int s_pthread_detach(pthread_t t) { return ohos_errno_to_linux(pthread_detach(t)); }
static int s_pthread_setname(pthread_t t, const char *name) {
  if (pthread_equal(t, pthread_self())) pthread_setname_np(name);
  return 0;
}
static int s_pthread_getname(pthread_t t, char *out, size_t sz) {
  return ohos_errno_to_linux(pthread_getname_np(t, out, sz));
}
static int s_pthread_getattr_np(pthread_t t, MuslAttr *a) {
  if (!a) return EINVAL;
  s_attr_init(a);
  if (!t) t = pthread_self();
  a->stack = pthread_get_stacksize_np(t);
  void *top = pthread_get_stackaddr_np(t);
  a->base = (top && a->stack) ? ((char *)top - a->stack) : NULL;
  return 0;
}

/* POSIX 无名信号量 (Mach semaphore，规避 macOS sem_init ENOSYS) */
typedef struct {
  _Atomic int count;
  semaphore_t wake;
} OhosSem;

static OhosSem *sem_alloc(int val) {
  OhosSem *s = malloc(sizeof *s);
  atomic_init(&s->count, val);
  semaphore_create(mach_task_self(), &s->wake, SYNC_POLICY_FIFO, 0);
  return s;
}
static OhosSem *ensure_sem(void *obj) {
  HostShell *sh = shell_of(obj);
  void *h = atomic_load(&sh->host);
  if (h) return (OhosSem *)h;
  OhosSem *n = sem_alloc(0);
  if (atomic_compare_exchange_strong(&sh->host, &h, n)) return n;
  semaphore_destroy(mach_task_self(), n->wake);
  free(n);
  return (OhosSem *)atomic_load(&sh->host);
}
static int s_sem_init(void *s, int pshared, unsigned val) {
  (void)pshared;
  atomic_store(&shell_of(s)->host, sem_alloc((int)val));
  return 0;
}
static int s_sem_destroy(void *s) {
  OhosSem *h = (OhosSem *)atomic_exchange(&shell_of(s)->host, NULL);
  if (h) {
    semaphore_destroy(mach_task_self(), h->wake);
    free(h);
  }
  return 0;
}
static int s_sem_post(void *s) {
  OhosSem *h = ensure_sem(s);
  if (atomic_fetch_add(&h->count, 1) < 0) semaphore_signal(h->wake);
  return 0;
}
static int s_sem_trywait(void *s) {
  OhosSem *h = ensure_sem(s);
  int c = atomic_load(&h->count);
  do {
    if (c <= 0) {
      ohos_set_errno(EAGAIN);
      return -1;
    }
  } while (!atomic_compare_exchange_weak(&h->count, &c, c - 1));
  return 0;
}
static int s_sem_wait(void *s) {
  OhosSem *h = ensure_sem(s);
  if (atomic_fetch_sub(&h->count, 1) > 0) return 0;
  while (semaphore_wait(h->wake) != KERN_SUCCESS) {
  }
  return 0;
}
static int s_sem_timedwait(void *s, const struct timespec *abs_timeout) {
  if (!abs_timeout) return s_sem_wait(s);
  if (s_sem_trywait(s) == 0) return 0;
  struct timespec now;
  clock_gettime(CLOCK_REALTIME, &now);
  int64_t diff_ns = ((int64_t)abs_timeout->tv_sec - (int64_t)now.tv_sec) * 1000000000LL +
                    ((int64_t)abs_timeout->tv_nsec - (int64_t)now.tv_nsec);
  if (diff_ns <= 0) {
    ohos_set_errno(ETIMEDOUT);
    return -1;
  }
  OhosSem *h = ensure_sem(s);
  if (atomic_fetch_sub(&h->count, 1) > 0) return 0;
  mach_timespec_t mts;
  mts.tv_sec = (unsigned int)(diff_ns / 1000000000LL);
  mts.tv_nsec = (clock_res_t)(diff_ns % 1000000000LL);
  kern_return_t kr = semaphore_timedwait(h->wake, mts);
  if (kr == KERN_SUCCESS) return 0;
  /* 超时归还占位计数；若并发刚被 sem_post 唤醒，则消费掉信号量并视为成功 */
  int cur = atomic_load(&h->count);
  while (cur < 0) {
    if (atomic_compare_exchange_weak(&h->count, &cur, cur + 1)) {
      ohos_set_errno(ETIMEDOUT);
      return -1;
    }
  }
  while (semaphore_wait(h->wake) != KERN_SUCCESS) {
  }
  return 0;
}
static int s_sched_get_priority_min(int policy) {
  int hp = (policy == 1) ? SCHED_FIFO : ((policy == 2) ? SCHED_RR : SCHED_OTHER);
  return sched_get_priority_min(hp);
}
static int s_sched_get_priority_max(int policy) {
  int hp = (policy == 1) ? SCHED_FIFO : ((policy == 2) ? SCHED_RR : SCHED_OTHER);
  return sched_get_priority_max(hp);
}
static int s_sem_getvalue(void *s, int *v) {
  int c = atomic_load(&ensure_sem(s)->count);
  *v = c < 0 ? 0 : c;
  return 0;
}

static pthread_t g_main_pthread;
static _Atomic int g_main_pthread_set = 0;

long ohos_gettid(void) {
  if (pthread_main_np() != 0) {
    if (!atomic_load(&g_main_pthread_set)) {
      g_main_pthread = pthread_self();
      atomic_store(&g_main_pthread_set, 1);
    }
    return (long)getpid();
  }
  uint64_t tid = 0;
  pthread_threadid_np(NULL, &tid);
  return (long)tid;
}

/* --------------------------------------------------------------------------
 * 5. 文件 / stat / statvfs / dirent / open / fcntl / ioctl / sysconf / locale
 * -------------------------------------------------------------------------- */
typedef struct {
  uint64_t st_dev, st_ino;
  uint32_t st_mode, st_nlink, st_uid, st_gid;
  uint64_t st_rdev, __pad;
  int64_t st_size;
  int32_t st_blksize, __pad2;
  int64_t st_blocks;
  struct timespec st_atim, st_mtim, st_ctim;
  uint32_t unused[2];
} LinuxStat;
_Static_assert(sizeof(LinuxStat) == 128, "ARM64 musl struct stat must be 128 bytes");

void ohos_stat_to_linux(const struct stat *host, void *out) {
  LinuxStat *a = (LinuxStat *)out;
  memset(a, 0, sizeof *a);
  a->st_dev = (uint64_t)host->st_dev;
  a->st_ino = (uint64_t)host->st_ino;
  a->st_mode = (uint32_t)host->st_mode;
  a->st_nlink = (uint32_t)host->st_nlink;
  a->st_uid = (uint32_t)host->st_uid;
  a->st_gid = (uint32_t)host->st_gid;
  a->st_rdev = (uint64_t)host->st_rdev;
  a->st_size = (int64_t)host->st_size;
  a->st_blksize = (int32_t)host->st_blksize;
  a->st_blocks = (int64_t)host->st_blocks;
  a->st_atim = host->st_atimespec;
  a->st_mtim = host->st_mtimespec;
  a->st_ctim = host->st_ctimespec;
}

/* musl aarch64 mbstate_t 为 8B（macOS 为 128B），直接查 8B 零态避免跨页越界 */
static int s_mbsinit(const uint32_t *ps) {
  return (!ps || (ps[0] == 0 && ps[1] == 0)) ? 1 : 0;
}

static int s_stat(const char *p, LinuxStat *a) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  struct stat hs;
  int r = stat(mapped, &hs);
  if (r < 0) ohos_set_errno(errno);
  else ohos_stat_to_linux(&hs, a);
  return r;
}
static int s_lstat(const char *p, LinuxStat *a) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  struct stat hs;
  int r = lstat(mapped, &hs);
  if (r < 0) ohos_set_errno(errno);
  else ohos_stat_to_linux(&hs, a);
  return r;
}
static int s_fstat(int fd, LinuxStat *a) {
  struct stat hs;
  int r = fstat(fd, &hs);
  if (r < 0) ohos_set_errno(errno);
  else ohos_stat_to_linux(&hs, a);
  return r;
}
static int s_fstatat(int dirfd, const char *p, LinuxStat *a, int flags) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  struct stat hs;
  int r = fstatat(dirfd == -100 ? AT_FDCWD : dirfd, mapped, &hs, (flags & 0x100) ? AT_SYMLINK_NOFOLLOW : 0);
  if (r < 0) ohos_set_errno(errno);
  else ohos_stat_to_linux(&hs, a);
  return r;
}

static int map_open_flags_l2d(int a) {
  int d = a & 3;
  if (a & 0100) d |= O_CREAT;
  if (a & 0200) d |= O_EXCL;
  if (a & 0400) d |= O_NOCTTY;
  if (a & 01000) d |= O_TRUNC;
  if (a & 02000) d |= O_APPEND;
  if (a & 04000) d |= O_NONBLOCK;
  if (a & 010000) d |= O_DSYNC;
  if (a & 040000) d |= O_DIRECTORY;
  if (a & 0100000) d |= O_NOFOLLOW;
  if (a & 02000000) d |= O_CLOEXEC;
  return d;
}
static int map_open_flags_d2l(int d) {
  int a = d & 3;
  if (d & O_APPEND) a |= 02000;
  if (d & O_NONBLOCK) a |= 04000;
  return a;
}

/* open/openat: AAPCS64 下可变参数 mode 就在寄存器 x2 / x3，直接按固定参数接收 */
static int s_openat(int dirfd, const char *p, int flags, int mode) {
  if (p && strcmp(p, "/dev/ashmem") == 0) {
    int afd = ohos_ashmem_open(flags);
    if (afd < 0) ohos_set_errno(errno);
    return afd;
  }
  int vfd = ohos_try_open_virtual_proc(p, flags);
  if (vfd != -2) {
    if (vfd < 0) ohos_set_errno(errno);
    return vfd;
  }
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  int dflags = map_open_flags_l2d(flags);
  mode_t dmode = 0;
  if (dflags & O_CREAT) {
    /* 兜底过滤未初始化寄存器高位垃圾或 0000 不可读写权限，防止创建锁死文件 */
    if ((mode & ~07777) != 0 || (mode & 0777) == 0) {
      dmode = 0644;
    } else {
      dmode = (mode_t)(mode & 07777);
    }
  }
  int r = openat(dirfd == -100 ? AT_FDCWD : dirfd, mapped, dflags, dmode);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_open(const char *p, int flags, int mode) { return s_openat(-100, p, flags, mode); }
static int s_creat(const char *p, int mode) {
  return s_open(p, 0100 /* L_O_CREAT */ | 01 /* L_O_WRONLY */ | 01000 /* L_O_TRUNC */, mode);
}

static FILE *s_fopen(const char *p, const char *mode) {
  int vfd = ohos_try_open_virtual_proc(p, 0);
  if (vfd != -2) {
    if (vfd < 0) {
      ohos_set_errno(errno);
      return NULL;
    }
    return fdopen(vfd, "r");
  }
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  FILE *f = fopen(mapped, mode);
  if (!f) {
    ohos_set_errno(errno);
  } else if (mode && strchr(mode, 'e')) {
    fcntl(fileno(f), F_SETFD, FD_CLOEXEC);
  }
  return f;
}
static int s_fclose(FILE *f) {
  if (f == stdin || f == stdout || f == stderr) return fflush(f);
  return fclose(f);
}

static ssize_t s_readlink(const char *p, char *b, size_t n) {
  ssize_t vr = ohos_try_readlink_virtual_proc(p, b, n);
  if (vr != -2) return vr;
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  ssize_t r = readlink(mapped, b, n);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static ssize_t s_readlinkat(int dirfd, const char *p, char *b, size_t n) {
  ssize_t vr = ohos_try_readlink_virtual_proc(p, b, n);
  if (vr != -2) return vr;
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  ssize_t r = readlinkat(dirfd == -100 ? AT_FDCWD : dirfd, mapped, b, n);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_access(const char *p, int mode) {
  if (ohos_is_virtual_proc_path(p)) return 0;
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  int r = access(mapped, mode);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_faccessat(int dirfd, const char *p, int mode, int flags) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  int df = (flags & 0x100 ? AT_SYMLINK_NOFOLLOW : 0) | (flags & 0x200 ? AT_EACCESS : 0);
  int r = faccessat(dirfd == -100 ? AT_FDCWD : dirfd, mapped, mode, df);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_unlinkat(int dirfd, const char *p, int flags) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  int r = unlinkat(dirfd == -100 ? AT_FDCWD : dirfd, mapped, (flags & 0x200) ? AT_REMOVEDIR : 0);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static void ensure_parent_dir_for_mapped(const char *mapped) {
  char par[1024];
  strlcpy(par, mapped, sizeof par);
  char *slash = strrchr(par, '/');
  if (slash && slash > par) {
    *slash = '\0';
    mkdir_p_host(par);
  }
}
static int s_mkdirat(int dirfd, const char *p, mode_t mode) {
  char mapped[1024];
  int is_mapped = ohos_map_path(p, mapped, sizeof mapped);
  if (is_mapped && (dirfd == -100 || mapped[0] == '/')) ensure_parent_dir_for_mapped(mapped);
  int r = mkdirat(dirfd == -100 ? AT_FDCWD : dirfd, mapped, mode);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_fchmodat(int dirfd, const char *p, mode_t mode, int flags) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  int r = fchmodat(dirfd == -100 ? AT_FDCWD : dirfd, mapped, mode, (flags & 0x100) ? AT_SYMLINK_NOFOLLOW : 0);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_utimensat(int dirfd, const char *p, const struct timespec times[2], int flags) {
  struct timespec h[2], *tp = NULL;
  if (times) {
    for (int i = 0; i < 2; i++) {
      h[i] = times[i];
      if (h[i].tv_nsec == 0x3fffffff) h[i].tv_nsec = UTIME_NOW;
      else if (h[i].tv_nsec == 0x3ffffffe) h[i].tv_nsec = UTIME_OMIT;
    }
    tp = h;
  }
  char mapped[1024];
  if (p) ohos_map_path(p, mapped, sizeof mapped);
  int r = p ? utimensat(dirfd == -100 ? AT_FDCWD : dirfd, mapped, tp, (flags & 0x100) ? AT_SYMLINK_NOFOLLOW : 0)
            : futimens(dirfd, tp);
  if (r < 0) ohos_set_errno(errno);
  return r;
}

typedef struct {
  uint64_t f_type, f_bsize, f_blocks, f_bfree, f_bavail, f_files, f_ffree;
  int32_t f_fsid[2];
  uint64_t f_namelen, f_frsize, f_flags, f_spare[4];
} LinuxStatfs;
_Static_assert(sizeof(LinuxStatfs) == 120, "linux aarch64 struct statfs size");

static void fill_linux_statfs(const struct statfs *h, LinuxStatfs *l) {
  memset(l, 0, sizeof *l);
  l->f_type = 0xef53ULL; /* EXT4_SUPER_MAGIC */
  l->f_bsize = h->f_bsize;
  l->f_blocks = h->f_blocks;
  l->f_bfree = h->f_bfree;
  l->f_bavail = h->f_bavail;
  l->f_files = h->f_files;
  l->f_ffree = h->f_ffree;
  l->f_fsid[0] = h->f_fsid.val[0];
  l->f_fsid[1] = h->f_fsid.val[1];
  l->f_namelen = 255;
  l->f_frsize = h->f_bsize;
  l->f_flags = 0;
}
static int s_statfs(const char *p, LinuxStatfs *out) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  struct statfs h;
  int r = statfs(mapped, &h);
  if (r < 0) { ohos_set_errno(errno); return -1; }
  if (out) fill_linux_statfs(&h, out);
  return 0;
}
static int s_fstatfs(int fd, LinuxStatfs *out) {
  struct statfs h;
  int r = fstatfs(fd, &h);
  if (r < 0) { ohos_set_errno(errno); return -1; }
  if (out) fill_linux_statfs(&h, out);
  return 0;
}
static int s_fchownat(int dirfd, const char *p, uid_t uid, gid_t gid, int flags) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  int r = fchownat(dirfd == -100 ? AT_FDCWD : dirfd, mapped, uid, gid,
                   (flags & 0x100) ? AT_SYMLINK_NOFOLLOW : 0);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_renameat(int oldfd, const char *oldp, int newfd, const char *newp) {
  char mo[1024], mn[1024];
  ohos_map_path(oldp, mo, sizeof mo);
  ohos_map_path(newp, mn, sizeof mn);
  int r = renameat(oldfd == -100 ? AT_FDCWD : oldfd, mo, newfd == -100 ? AT_FDCWD : newfd, mn);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_mknodat(int dirfd, const char *p, mode_t mode, dev_t dev) {
  (void)dirfd; (void)p; (void)mode; (void)dev;
  ohos_set_errno(EPERM);
  return -1;
}
static int s_linkat(int oldfd, const char *oldp, int newfd, const char *newp, int flags) {
  char mo[1024], mn[1024];
  ohos_map_path(oldp, mo, sizeof mo);
  ohos_map_path(newp, mn, sizeof mn);
  int r = linkat(oldfd == -100 ? AT_FDCWD : oldfd, mo, newfd == -100 ? AT_FDCWD : newfd, mn,
                 (flags & 0x400) ? AT_SYMLINK_FOLLOW : 0);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_symlinkat(const char *target, int newfd, const char *linkpath) {
  char mt[1024], ml[1024];
  ohos_map_path(target, mt, sizeof mt);
  ohos_map_path(linkpath, ml, sizeof ml);
  int r = symlinkat(mt, newfd == -100 ? AT_FDCWD : newfd, ml);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static pid_t s_fork(void) {
  ohos_set_errno(EPERM);
  return -1;
}
static int s_execve(const char *path, char *const argv[], char *const envp[]) {
  (void)path; (void)argv; (void)envp;
  ohos_set_errno(EACCES);
  return -1;
}
static int s_execvp(const char *file, char *const argv[]) {
  (void)file; (void)argv;
  ohos_set_errno(EACCES);
  return -1;
}

typedef struct {
  short l_type, l_whence;
  int64_t l_start, l_len;
  int l_pid;
} LinuxFlock;

static int s_fcntl(int fd, int cmd, long arg) {
  int r = -1;
  switch (cmd) {
    case 0: /* F_DUPFD */
      r = ohos_events_duplicated(fd, fcntl(fd, F_DUPFD, (int)arg));
      break;
    case 1: /* F_GETFD */
      r = fcntl(fd, F_GETFD);
      break;
    case 2: /* F_SETFD */
      r = fcntl(fd, F_SETFD, (int)arg);
      break;
    case 3: { /* F_GETFL */
      int f = fcntl(fd, F_GETFL);
      r = f < 0 ? f : map_open_flags_d2l(f);
      break;
    }
    case 4: /* F_SETFL */
      r = fcntl(fd, F_SETFL, map_open_flags_l2d((int)arg));
      break;
    case 5: case 6: case 7: {
      LinuxFlock *lf = (LinuxFlock *)(uintptr_t)arg;
      struct flock df = {0};
      df.l_start = lf->l_start;
      df.l_len = lf->l_len;
      df.l_pid = lf->l_pid;
      df.l_whence = lf->l_whence;
      df.l_type = lf->l_type == 0 ? F_RDLCK : lf->l_type == 1 ? F_WRLCK : F_UNLCK;
      r = fcntl(fd, cmd == 5 ? F_GETLK : cmd == 6 ? F_SETLK : F_SETLKW, &df);
      if (cmd == 5 && r == 0) {
        lf->l_start = df.l_start;
        lf->l_len = df.l_len;
        lf->l_pid = df.l_pid;
        lf->l_whence = df.l_whence;
        lf->l_type = df.l_type == F_RDLCK ? 0 : df.l_type == F_WRLCK ? 1 : 2;
      }
      break;
    }
    case 1030: /* F_DUPFD_CLOEXEC */
      r = ohos_events_duplicated(fd, fcntl(fd, F_DUPFD_CLOEXEC, (int)arg));
      break;
    default:
      ohos_set_errno(EINVAL);
      return -1;
  }
  if (r < 0) ohos_set_errno(errno);
  return r;
}

static int s_ioctl(int fd, int request, void *arg) {
  unsigned req = (unsigned)request;
  int ash_handled = 0;
  int ash_r = ohos_ashmem_ioctl(fd, req, (uintptr_t)arg, &ash_handled);
  if (ash_handled) {
    if (ash_r < 0) ohos_set_errno(errno);
    return ash_r;
  }
  int r = -1;
  switch (req) {
    case 0x5421: r = ioctl(fd, FIONBIO, arg); break;
    case 0x541B: r = ioctl(fd, FIONREAD, arg); break;
    case 0x5452: r = ioctl(fd, FIOASYNC, arg); break;
    case 0x5413: r = ioctl(fd, TIOCGWINSZ, arg); break;
    case 0x5450: /* FIONCLEX */
    case 0x5451: { /* FIOCLEX */
      int f = fcntl(fd, F_GETFD);
      r = (f < 0) ? -1 : fcntl(fd, F_SETFD, req == 0x5451 ? (f | FD_CLOEXEC) : (f & ~FD_CLOEXEC));
      break;
    }
    default:
      ohos_set_errno(ENOTTY);
      return -1;
  }
  if (r < 0) ohos_set_errno(errno);
  return r;
}

typedef struct {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[256];
} LinuxDirent;

static __thread LinuxDirent t_dirent;
static DIR *s_opendir(const char *p) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  DIR *d = opendir(mapped);
  if (!d) ohos_set_errno(errno);
  return d;
}

static LinuxDirent *s_readdir(DIR *d) {
  struct dirent *e = readdir(d);
  if (!e) return NULL;
  t_dirent.d_ino = e->d_ino;
  t_dirent.d_off = 0;
  t_dirent.d_type = e->d_type;
  t_dirent.d_reclen = sizeof t_dirent;
  strlcpy(t_dirent.d_name, e->d_name, sizeof t_dirent.d_name);
  return &t_dirent;
}

static int s_readdir_r(DIR *d, LinuxDirent *entry, LinuxDirent **result) {
  struct dirent *e = readdir(d);
  if (!e) {
    if (result) *result = NULL;
    return 0;
  }
  if (entry) {
    entry->d_ino = e->d_ino;
    entry->d_off = 0;
    entry->d_type = e->d_type;
    entry->d_reclen = sizeof *entry;
    strlcpy(entry->d_name, e->d_name, sizeof entry->d_name);
  }
  if (result) *result = entry;
  return 0;
}

/* 路径重映射 + errno 精确翻译的 POSIX 文件/I/O 包装 */
static int s_unlink(const char *p) { char m[1024]; ohos_map_path(p, m, sizeof m); int r = unlink(m); if (r < 0) ohos_set_errno(errno); return r; }
static int s_remove(const char *p) { char m[1024]; ohos_map_path(p, m, sizeof m); int r = remove(m); if (r < 0) ohos_set_errno(errno); return r; }
static int s_mkdir(const char *p, mode_t mode) {
  char m[1024];
  if (ohos_map_path(p, m, sizeof m)) ensure_parent_dir_for_mapped(m);
  int r = mkdir(m, mode);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_rmdir(const char *p) { char m[1024]; ohos_map_path(p, m, sizeof m); int r = rmdir(m); if (r < 0) ohos_set_errno(errno); return r; }
static int s_rename(const char *a, const char *b) { char ma[1024], mb[1024]; ohos_map_path(a, ma, sizeof ma); ohos_map_path(b, mb, sizeof mb); int r = rename(ma, mb); if (r < 0) ohos_set_errno(errno); return r; }
static int s_chmod(const char *p, mode_t mode) { char m[1024]; ohos_map_path(p, m, sizeof m); int r = chmod(m, mode); if (r < 0) ohos_set_errno(errno); return r; }
static int s_truncate(const char *p, off_t len) { char m[1024]; ohos_map_path(p, m, sizeof m); int r = truncate(m, len); if (r < 0) ohos_set_errno(errno); return r; }
static char *s_realpath(const char *p, char *res) { char m[1024]; ohos_map_path(p, m, sizeof m); char *r = realpath(m, res); if (!r) ohos_set_errno(errno); return r; }
static int s_chdir(const char *p) { char m[1024]; ohos_map_path(p, m, sizeof m); int r = chdir(m); if (r < 0) ohos_set_errno(errno); return r; }
static int s_link(const char *a, const char *b) { char ma[1024], mb[1024]; ohos_map_path(a, ma, sizeof ma); ohos_map_path(b, mb, sizeof mb); int r = link(ma, mb); if (r < 0) ohos_set_errno(errno); return r; }
static int s_symlink(const char *a, const char *b) { char ma[1024], mb[1024]; ohos_map_path(a, ma, sizeof ma); ohos_map_path(b, mb, sizeof mb); int r = symlink(ma, mb); if (r < 0) ohos_set_errno(errno); return r; }
static int s_utime(const char *p, const struct utimbuf *t) { char m[1024]; ohos_map_path(p, m, sizeof m); int r = utime(m, t); if (r < 0) ohos_set_errno(errno); return r; }

static ssize_t s_readv(int fd, const struct iovec *iov, int iovcnt) { ssize_t r = readv(fd, iov, iovcnt); if (r < 0) ohos_set_errno(errno); return r; }
static ssize_t s_preadv(int fd, const struct iovec *iov, int iovcnt, off_t off) {
  if (iovcnt < 0) { ohos_set_errno(EINVAL); return -1; }
  ssize_t total = 0;
  for (int i = 0; i < iovcnt; i++) {
    if (!iov[i].iov_len) continue;
    ssize_t r = pread(fd, iov[i].iov_base, iov[i].iov_len, off + total);
    if (r < 0) {
      if (total > 0) return total;
      ohos_set_errno(errno);
      return -1;
    }
    total += r;
    if ((size_t)r < iov[i].iov_len) break;
  }
  return total;
}
static ssize_t s_pwritev(int fd, const struct iovec *iov, int iovcnt, off_t off) {
  if (iovcnt < 0) { ohos_set_errno(EINVAL); return -1; }
  ssize_t total = 0;
  for (int i = 0; i < iovcnt; i++) {
    if (!iov[i].iov_len) continue;
    ssize_t r = pwrite(fd, iov[i].iov_base, iov[i].iov_len, off + total);
    if (r < 0) {
      if (total > 0) return total;
      ohos_set_errno(errno);
      return -1;
    }
    total += r;
    if ((size_t)r < iov[i].iov_len) break;
  }
  return total;
}
static int s_futimes(int fd, const struct timeval tv[2]) {
  int r = futimes(fd, tv);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static long s_times(struct tms *buf) {
  clock_t r = times(buf);
  if (r == (clock_t)-1) ohos_set_errno(errno);
  return (long)r;
}
static void s_seekdir(DIR *d, long loc) { if (d) seekdir(d, loc); }
static long s_telldir(DIR *d) { return d ? telldir(d) : -1; }
static int s_getchar(void) { return getchar(); }
static ssize_t s_getline(char **lineptr, size_t *n, FILE *stream) {
  ssize_t r = getline(lineptr, n, stream);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_ilogbf(float x) { return ilogbf(x); }
static double s_logb(double x) { return logb(x); }
static float s_logbf(float x) { return logbf(x); }
static int s_sigsuspend(const void *mask) {
  (void)mask;
  ohos_set_errno(EINTR);
  return -1;
}
static char *s_strsep(char **stringp, const char *delim) { return strsep(stringp, delim); }
static const uint32_t *s_get_crc_table(void) {
  typedef const uint32_t *(*fn_t)(void);
  static fn_t fn = NULL;
  if (!fn) {
    void *h = dlopen("/usr/lib/libz.1.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (h) fn = (fn_t)dlsym(h, "get_crc_table");
  }
  return fn ? fn() : NULL;
}
static ssize_t s_writev(int fd, const struct iovec *iov, int iovcnt) { ssize_t r = writev(fd, iov, iovcnt); if (r < 0) ohos_set_errno(errno); return r; }
static ssize_t s_pread(int fd, void *buf, size_t n, off_t off) { ssize_t r = pread(fd, buf, n, off); if (r < 0) ohos_set_errno(errno); return r; }
static ssize_t s_pwrite(int fd, const void *buf, size_t n, off_t off) { ssize_t r = pwrite(fd, buf, n, off); if (r < 0) ohos_set_errno(errno); return r; }
static off_t s_lseek(int fd, off_t off, int whence) { off_t r = lseek(fd, off, whence); if (r < 0) ohos_set_errno(errno); return r; }
static int s_fsync(int fd) { int r = fsync(fd); if (r < 0) ohos_set_errno(errno); return r; }
static int s_ftruncate(int fd, off_t len) { int r = ftruncate(fd, len); if (r < 0) ohos_set_errno(errno); return r; }
static int s_fallocate_common(int fd, int mode, off_t offset, off_t len) {
  if (offset < 0 || len <= 0) return EINVAL;
  struct stat st;
  if (fstat(fd, &st) != 0) return errno;
  off_t need = offset + len;
  if (need < offset) return EFBIG;
  if (!(mode & 1 /* FALLOC_FL_KEEP_SIZE */) && need > st.st_size) {
    fstore_t fst = {F_ALLOCATECONTIG, F_PEOFPOSMODE, 0, need - st.st_size, 0};
    if (fcntl(fd, F_PREALLOCATE, &fst) < 0) {
      fst.fst_flags = F_ALLOCATEALL;
      (void)fcntl(fd, F_PREALLOCATE, &fst);
    }
    if (ftruncate(fd, need) != 0) return errno;
  }
  return 0;
}
static int s_fallocate(int fd, int mode, off_t offset, off_t len) {
  int e = s_fallocate_common(fd, mode, offset, len);
  if (e != 0) { ohos_set_errno(e); return -1; }
  return 0;
}
static int s_posix_fallocate(int fd, off_t offset, off_t len) {
  int e = s_fallocate_common(fd, 0, offset, len);
  return e ? ohos_errno_to_linux(e) : 0;
}

/* Linux aarch64 struct sysinfo (112B) */
typedef struct {
  int64_t uptime;
  uint64_t loads[3];
  uint64_t totalram;
  uint64_t freeram;
  uint64_t sharedram;
  uint64_t bufferram;
  uint64_t totalswap;
  uint64_t freeswap;
  uint16_t procs;
  uint16_t pad;
  uint64_t totalhigh;
  uint64_t freehigh;
  uint32_t mem_unit;
  uint32_t _pad2;
} LinuxSysinfo;
_Static_assert(sizeof(LinuxSysinfo) == 112, "linux aarch64 struct sysinfo size");

static int s_sysinfo(LinuxSysinfo *info) {
  if (!info) { ohos_set_errno(EFAULT); return -1; }
  memset(info, 0, sizeof *info);
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  info->uptime = ts.tv_sec > 0 ? ts.tv_sec : 1;
  uint64_t mem = 8ULL * 1024 * 1024 * 1024;
  size_t msz = sizeof mem;
  (void)sysctlbyname("hw.memsize", &mem, &msz, NULL, 0);
  info->totalram = mem;
  info->freeram = mem / 2;
  info->procs = 64;
  info->mem_unit = 1;
  return 0;
}

static int s_clock_nanosleep(int clockid, int flags, const struct timespec *req, struct timespec *rem) {
  if (!req || req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
    return ohos_errno_to_linux(EINVAL);
  }
  struct timespec rel = *req;
  if (flags & 1 /* TIMER_ABSTIME */) {
    struct timespec now;
    clock_gettime(clockid == 0 ? CLOCK_REALTIME : CLOCK_MONOTONIC, &now);
    rel.tv_sec -= now.tv_sec;
    rel.tv_nsec -= now.tv_nsec;
    if (rel.tv_nsec < 0) { rel.tv_nsec += 1000000000L; rel.tv_sec--; }
    if (rel.tv_sec < 0) return 0;
  }
  int r = nanosleep(&rel, (flags & 1) ? NULL : rem);
  return r == 0 ? 0 : ohos_errno_to_linux(errno);
}

static int s_alphasort(const LinuxDirent **a, const LinuxDirent **b) {
  return strcmp((*a)->d_name, (*b)->d_name);
}
static int s_scandir(const char *path, LinuxDirent ***namelist,
                     int (*filter)(const LinuxDirent *),
                     int (*compar)(const LinuxDirent **, const LinuxDirent **)) {
  if (!path || !namelist) { ohos_set_errno(EINVAL); return -1; }
  DIR *d = s_opendir(path);
  if (!d) return -1;
  size_t cap = 16, cnt = 0;
  LinuxDirent **arr = malloc(cap * sizeof *arr);
  if (!arr) { closedir(d); ohos_set_errno(ENOMEM); return -1; }
  LinuxDirent *ent;
  while ((ent = s_readdir(d)) != NULL) {
    if (filter && !filter(ent)) continue;
    LinuxDirent *copy = malloc(sizeof *copy);
    if (!copy) {
      for (size_t i = 0; i < cnt; i++) free(arr[i]);
      free(arr);
      closedir(d);
      ohos_set_errno(ENOMEM);
      return -1;
    }
    *copy = *ent;
    if (cnt >= cap) {
      cap *= 2;
      LinuxDirent **grown = realloc(arr, cap * sizeof *arr);
      if (!grown) {
        free(copy);
        for (size_t i = 0; i < cnt; i++) free(arr[i]);
        free(arr);
        closedir(d);
        ohos_set_errno(ENOMEM);
        return -1;
      }
      arr = grown;
    }
    arr[cnt++] = copy;
  }
  closedir(d);
  if (compar && cnt > 1) {
    qsort(arr, cnt, sizeof *arr, (int (*)(const void *, const void *))compar);
  }
  *namelist = arr;
  return (int)cnt;
}

static int s_fnmatch(const char *pat, const char *str, int lflags) {
  /* Linux: FNM_PATHNAME=1, FNM_NOESCAPE=2, FNM_PERIOD=4, FNM_CASEFOLD=16
     Darwin: FNM_NOESCAPE=1, FNM_PATHNAME=2, FNM_PERIOD=4, FNM_CASEFOLD=16 */
  int df = 0;
  if (lflags & 1) df |= FNM_PATHNAME;
  if (lflags & 2) df |= FNM_NOESCAPE;
  if (lflags & 4) df |= FNM_PERIOD;
  if (lflags & 16) df |= FNM_CASEFOLD;
  return fnmatch(pat, str, df);
}

static int map_rlimit_l2d(int lres) {
  switch (lres) {
    case 0: return RLIMIT_CPU;
    case 1: return RLIMIT_FSIZE;
    case 2: return RLIMIT_DATA;
    case 3: return RLIMIT_STACK;
    case 4: return RLIMIT_CORE;
    case 5: return RLIMIT_RSS;
    case 6: return RLIMIT_NPROC;
    case 7: return RLIMIT_NOFILE;
    case 8: return RLIMIT_MEMLOCK;
    case 9: return RLIMIT_AS;
    default: return -1;
  }
}
static int s_getrlimit(int res, struct rlimit *rl) {
  if (!rl) { ohos_set_errno(EFAULT); return -1; }
  int dr = map_rlimit_l2d(res);
  if (dr < 0) { rl->rlim_cur = rl->rlim_max = ~(uint64_t)0; return 0; }
  struct rlimit h;
  if (getrlimit(dr, &h) != 0) { ohos_set_errno(errno); return -1; }
  rl->rlim_cur = (h.rlim_cur == RLIM_INFINITY) ? ~(uint64_t)0 : h.rlim_cur;
  rl->rlim_max = (h.rlim_max == RLIM_INFINITY) ? ~(uint64_t)0 : h.rlim_max;
  return 0;
}
static int s_setrlimit(int res, const struct rlimit *rl) {
  if (!rl) { ohos_set_errno(EFAULT); return -1; }
  int dr = map_rlimit_l2d(res);
  if (dr < 0) return 0;
  struct rlimit h;
  h.rlim_cur = (rl->rlim_cur == ~(uint64_t)0) ? RLIM_INFINITY : rl->rlim_cur;
  h.rlim_max = (rl->rlim_max == ~(uint64_t)0) ? RLIM_INFINITY : rl->rlim_max;
  int r = setrlimit(dr, &h);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_setpriority(int which, id_t who, int prio) {
  int r = setpriority(which, who, prio);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_getpriority(int which, id_t who) {
  errno = 0;
  int r = getpriority(which, who);
  if (r == -1 && errno != 0) ohos_set_errno(errno);
  return r;
}
typedef struct { int arena, ordblks, smblks, hblks, hblkhd, usmblks, fsmblks, uordblks, fordblks, keepcost; } LinuxMallinfo;
typedef struct { size_t arena, ordblks, smblks, hblks, hblkhd, usmblks, fsmblks, uordblks, fordblks, keepcost; } LinuxMallinfo2;
static LinuxMallinfo s_mallinfo(void) {
  LinuxMallinfo m = {0};
  malloc_statistics_t st = {0};
  malloc_zone_statistics(NULL, &st);
  m.arena = (int)(st.size_allocated & 0x7fffffff);
  m.uordblks = (int)(st.size_in_use & 0x7fffffff);
  m.fordblks = (int)((st.size_allocated > st.size_in_use ? st.size_allocated - st.size_in_use : 0) & 0x7fffffff);
  return m;
}
static LinuxMallinfo2 s_mallinfo2(void) {
  LinuxMallinfo2 m = {0};
  malloc_statistics_t st = {0};
  malloc_zone_statistics(NULL, &st);
  m.arena = st.size_allocated;
  m.uordblks = st.size_in_use;
  m.fordblks = st.size_allocated > st.size_in_use ? st.size_allocated - st.size_in_use : 0;
  return m;
}
static int s_sigrtmin(void) { return 35; }
static int s_sigrtmax(void) { return 64; }
static int s_fchmod(int fd, mode_t mode) { int r = fchmod(fd, mode); if (r < 0) ohos_set_errno(errno); return r; }
static int s_pipe(int fds[2]) { int r = pipe(fds); if (r < 0) ohos_set_errno(errno); return r; }

typedef struct {
  uint64_t bsize, frsize, blocks, bfree, bavail, files, ffree, favail, fsid, flag, namemax;
  uint32_t reserved[6];
} LinuxStatvfs;

static int s_statvfs(const char *p, LinuxStatvfs *a) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  struct statfs h;
  if (statfs(mapped, &h) != 0) {
    ohos_set_errno(errno);
    return -1;
  }
  memset(a, 0, sizeof *a);
  a->bsize = a->frsize = h.f_bsize;
  a->blocks = h.f_blocks;
  a->bfree = h.f_bfree;
  a->bavail = h.f_bavail;
  a->files = h.f_files;
  a->ffree = a->favail = h.f_ffree;
  a->namemax = 255;
  return 0;
}

static ssize_t s_sendfile(int out_fd, int in_fd, off_t *offset, size_t count) {
  off_t pos = offset ? *offset : lseek(in_fd, 0, SEEK_CUR);
  if (pos < 0) {
    ohos_set_errno(errno);
    return -1;
  }
  char buf[16384];
  size_t done = 0;
  while (done < count) {
    size_t chunk = count - done < sizeof buf ? count - done : sizeof buf;
    ssize_t n = pread(in_fd, buf, chunk, pos);
    if (n <= 0) break;
    ssize_t w = write(out_fd, buf, (size_t)n);
    if (w <= 0) break;
    pos += w;
    done += (size_t)w;
  }
  if (offset) *offset = pos;
  else lseek(in_fd, pos, SEEK_SET);
  return (ssize_t)done;
}

/* sysconf —— 必须使用 OHOS musl unistd.h 编号！ */
static long s_sysconf(int name) {
  switch (name) {
    case 0: return sysconf(_SC_ARG_MAX);         /* _SC_ARG_MAX */
    case 1: return sysconf(_SC_CHILD_MAX);       /* _SC_CHILD_MAX */
    case 2: return 100;                          /* _SC_CLK_TCK */
    case 4: return sysconf(_SC_OPEN_MAX);        /* _SC_OPEN_MAX */
    case 30: {                                   /* _SC_PAGESIZE / _SC_PAGE_SIZE */
      /* Dart VM (libflutter.so) 编译期 FfiCallbackMetadata 硬编码 kPageSize=0x2000 (4KB*2)，
       * 若收到 16384 会把首跳板偏移算成 (addr & 0x3FFF) > 0x2000 踩穿元数据；
       * 其余库（如 Chromium PartitionAlloc / libxwebcore.so）必须拿到真实 16KB 宿主页大小。 */
      OhosElfModule *cm = ohos_elf_module_for_addr(__builtin_return_address(0));
      if (cm && (strstr(cm->soname, "flutter") || strstr(cm->name, "flutter"))) return 4096;
      return 16384;
    }
    case 83: return sysconf(_SC_NPROCESSORS_CONF);
    case 84: return sysconf(_SC_NPROCESSORS_ONLN);
    case 85: return sysconf(_SC_PHYS_PAGES);
    case 86: return sysconf(_SC_PHYS_PAGES) / 2;
    default:
      ohos_set_errno(EINVAL);
      return -1;
  }
}

static int s_getpagesize(void) {
  OhosElfModule *cm = ohos_elf_module_for_addr(__builtin_return_address(0));
  if (cm && (strstr(cm->soname, "flutter") || strstr(cm->name, "flutter"))) return 4096;
  return 16384;
}

static unsigned long s_getauxval(unsigned long type) {
  if (type == 6 /* AT_PAGESZ */) {
    OhosElfModule *cm = ohos_elf_module_for_addr(__builtin_return_address(0));
    if (cm && (strstr(cm->soname, "flutter") || strstr(cm->name, "flutter"))) return 4096;
    return 16384;
  }
  if (type == 16 /* AT_HWCAP */) return 0x1b2e7fbUL;
  if (type == 17 /* AT_CLKTCK */) return 100;
  return 0;
}

static clockid_t map_clock_l2d(int id) {
  switch (id) {
    case 0: case 5: return CLOCK_REALTIME;
    case 2: return CLOCK_PROCESS_CPUTIME_ID;
    case 3: return CLOCK_THREAD_CPUTIME_ID;
    case 4: return CLOCK_MONOTONIC_RAW;
    default: return CLOCK_MONOTONIC;
  }
}
static int s_clock_gettime(int id, struct timespec *t) {
  int r = clock_gettime(map_clock_l2d(id), t);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_clock_getres(int id, struct timespec *t) {
  int r = clock_getres(map_clock_l2d(id), t);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
typedef struct { int64_t tv_sec, tv_usec; } LinuxTimeval;
static int s_gettimeofday(LinuxTimeval *tv, void *tz) {
  struct timeval h;
  int r = gettimeofday(&h, tz);
  if (!r && tv) {
    tv->tv_sec = h.tv_sec;
    tv->tv_usec = h.tv_usec;
  }
  if (r < 0) ohos_set_errno(errno);
  return r;
}

typedef struct {
  int64_t time;
  uint16_t millitm;
  int16_t timezone;
  int16_t dstflag;
  int16_t _pad;
} OhosTimeb;
_Static_assert(sizeof(OhosTimeb) == 16 && offsetof(OhosTimeb, millitm) == 8 &&
                   offsetof(OhosTimeb, timezone) == 10 && offsetof(OhosTimeb, dstflag) == 12,
               "musl aarch64 struct timeb ABI mismatch");
static int s_ftime(OhosTimeb *tp) {
  if (!tp) { ohos_set_errno(EFAULT); return -1; }
  struct timeval tv;
  struct timezone tz;
  memset(&tz, 0, sizeof tz);
  if (gettimeofday(&tv, &tz) != 0) {
    ohos_set_errno(errno);
    return -1;
  }
  tp->time = (int64_t)tv.tv_sec;
  tp->millitm = (uint16_t)(tv.tv_usec / 1000);
  tp->timezone = (int16_t)tz.tz_minuteswest;
  tp->dstflag = (int16_t)tz.tz_dsttime;
  tp->_pad = 0;
  return 0;
}

static void subpage_wx_register(uintptr_t lo, uintptr_t hi);

static void *s_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
  int df = flags & 3;
  if (flags & 0x10) df |= MAP_FIXED;
  if (flags & 0x20) df |= MAP_ANON;
  if (flags & 0x4000) df |= MAP_NORESERVE;
  int hprot = prot & (PROT_READ | PROT_WRITE | PROT_EXEC);
  void *p = MAP_FAILED;
  /* Apple Silicon macOS:
   * 1) 对未签名磁盘文件 (如 Linux ELF / libapp.so) 直接 mmap PROT_EXEC 执行会触发 AMFI CS_KILL!
   *    改为匿名映射 + pread 读入 + icache flush + mprotect(RX)。
   * 2) 匿名 RWX (prot=7) 在 macOS 上需 MAP_JIT (或无 jit entitlement 时回退 RW 避免立即失败)。 */
  if (!(flags & 0x20) && (hprot & PROT_EXEC) && fd >= 0 && len > 0) {
    int adf = (df & ~(MAP_SHARED | MAP_PRIVATE)) | MAP_PRIVATE | MAP_ANON;
    void *ap = mmap(addr, len, PROT_READ | PROT_WRITE, adf, -1, 0);
    if (ap != MAP_FAILED) {
      size_t done = 0;
      while (done < len) {
        ssize_t n = pread(fd, (uint8_t *)ap + done, len - done, off + (off_t)done);
        if (n <= 0) break;
        done += (size_t)n;
      }
      __builtin___clear_cache((char *)ap, (char *)ap + len);
      int final_prot = (hprot & PROT_WRITE) ? (PROT_READ | PROT_EXEC) : hprot;
      (void)mprotect(ap, len, final_prot);
      p = ap;
    }
  } else {
    int try_df = df;
    if ((flags & 0x20) && (hprot & PROT_WRITE) && (hprot & PROT_EXEC)) {
      try_df |= MAP_JIT;
    }
    p = mmap(addr, len, hprot, try_df, (flags & 0x20) ? -1 : fd, off);
    if (p == MAP_FAILED && (try_df & MAP_JIT)) {
      /* 无 MAP_JIT entitlement 时尝试普通匿名 RWX，仍遭 EACCES/EPERM 则回退 RW 并纳管 subpage_wx */
      p = mmap(addr, len, hprot, df, -1, off);
      if (p == MAP_FAILED && (errno == EACCES || errno == EPERM)) {
        void *rw = mmap(addr, len, PROT_READ | PROT_WRITE, df, -1, 0);
        if (rw != MAP_FAILED) {
          size_t pg = (size_t)getpagesize();
          uintptr_t lo = (uintptr_t)rw & ~(pg - 1u);
          uintptr_t hi = ((uintptr_t)rw + len + pg - 1u) & ~(pg - 1u);
          subpage_wx_register(lo, hi);
          p = rw;
        }
      }
    }
  }
  if (exit_trace_on()) {
    exit_trace_install_sigs();
    if ((hprot & PROT_EXEC) || p == MAP_FAILED) {
      fprintf(stderr, "[hapsim-exit] mmap(len=%zu prot=0x%x flags=0x%x fd=%d) -> %p err=%d lr=%p\n",
              len, prot, flags, fd, p, p == MAP_FAILED ? errno : 0, __builtin_return_address(0));
      fflush(stderr);
    }
  }
  if (p == MAP_FAILED) ohos_set_errno(errno);
  return p;
}
/* --------------------------------------------------------------------------
 * Apple Silicon 16KB 宿主页上的 4KB 亚页 / V8 JIT RWX 透明 W^X 切换器
 * 1) 解决 Dart VM FfiCallbackMetadata 按 4KB/8KB 在同一 16KB 宿主页内混布
 *    [RX 代码跳板] + [RW 元数据] 导致的 SIGBUS；
 * 2) 解决 V8 (libmmv8.so PageAllocator::SetPermissions) 在无 MAP_JIT 时调用
 *    mprotect(RWX) 返回 EACCES 触发 brk #0：将区间登记入表并先给 RW，按 16KB
 *    单页在取指执行 (pc == fault_addr) 与数据写入间透明往返切 RX <-> RW。
 * 仅拦截命中 g_subpage_wx 登记区间的 SIGBUS/SIGSEGV，其余原样链式转发。
 * -------------------------------------------------------------------------- */
#define SUBPAGE_WX_MAX 256
typedef struct {
  _Atomic uintptr_t lo; /* 区间起址（16KB 对齐），0 表示空闲槽 */
  _Atomic uintptr_t hi; /* 区间止址（16KB 对齐，开区间） */
} SubpageWxEntry;

static SubpageWxEntry g_subpage_wx[SUBPAGE_WX_MAX];
static _Atomic int g_subpage_wx_installed = 0;

static void subpage_wx_sig_handler(int sig, siginfo_t *si, void *uctx) {
  uintptr_t fault_addr = si ? (uintptr_t)si->si_addr : 0;
  uintptr_t pc = 0;
#ifdef __aarch64__
  ucontext_t *uc = (ucontext_t *)uctx;
  if (uc && uc->uc_mcontext) pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
#endif
  if (fault_addr) {
    for (int i = 0; i < SUBPAGE_WX_MAX; i++) {
      uintptr_t elo = atomic_load_explicit(&g_subpage_wx[i].lo, memory_order_acquire);
      if (!elo) continue;
      uintptr_t ehi = atomic_load_explicit(&g_subpage_wx[i].hi, memory_order_acquire);
      if (fault_addr >= elo && fault_addr < ehi) {
        uintptr_t pg_base = fault_addr & ~(uintptr_t)0x3FFFULL;
        if (pc == fault_addr) {
          /* 指令取指跳入纳管区：刷该 16KB 页 I-Cache 并切回 RX */
          __builtin___clear_cache((char *)pg_base, (char *)pg_base + 16384u);
          (void)mprotect((void *)pg_base, 16384u, PROT_READ | PROT_EXEC);
        } else {
          /* 数据写入纳管区（JIT 写码 / 同页 RW 元数据）：切回 RW 允许写入 */
          (void)mprotect((void *)pg_base, 16384u, PROT_READ | PROT_WRITE);
        }
        return;
      }
    }
  }
  struct sigaction *prev = (sig == SIGBUS) ? &g_subpage_prev_bus : &g_subpage_prev_segv;
  if ((prev->sa_flags & SA_SIGINFO) && prev->sa_sigaction) {
    prev->sa_sigaction(sig, si, uctx);
    return;
  }
  if (prev->sa_handler && prev->sa_handler != SIG_DFL && prev->sa_handler != SIG_IGN) {
    prev->sa_handler(sig);
    return;
  }
  signal(sig, SIG_DFL);
  raise(sig);
}

static void subpage_wx_ensure_handler(void) {
  struct sigaction cur;
  if (sigaction(SIGBUS, NULL, &cur) == 0 && cur.sa_sigaction == subpage_wx_sig_handler) {
    return;
  }
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = subpage_wx_sig_handler;
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  struct sigaction old_bus, old_segv;
  if (sigaction(SIGBUS, &sa, &old_bus) == 0 && old_bus.sa_sigaction != subpage_wx_sig_handler) {
    g_subpage_prev_bus = old_bus;
  }
  if (sigaction(SIGSEGV, &sa, &old_segv) == 0 && old_segv.sa_sigaction != subpage_wx_sig_handler) {
    g_subpage_prev_segv = old_segv;
  }
  atomic_store_explicit(&g_subpage_wx_installed, 1, memory_order_release);
}

static void subpage_wx_register(uintptr_t lo, uintptr_t hi) {
  if (!lo || hi <= lo) return;
  subpage_wx_ensure_handler();
  for (int i = 0; i < SUBPAGE_WX_MAX; i++) {
    uintptr_t elo = atomic_load_explicit(&g_subpage_wx[i].lo, memory_order_acquire);
    if (!elo) continue;
    uintptr_t ehi = atomic_load_explicit(&g_subpage_wx[i].hi, memory_order_acquire);
    /* 相邻或重叠区间原地合并，节省槽位 */
    if (lo <= ehi && hi >= elo) {
      if (hi > ehi) atomic_store_explicit(&g_subpage_wx[i].hi, hi, memory_order_release);
      if (lo < elo) atomic_store_explicit(&g_subpage_wx[i].lo, lo, memory_order_release);
      return;
    }
  }
  for (int i = 0; i < SUBPAGE_WX_MAX; i++) {
    uintptr_t expected = 0;
    if (atomic_load_explicit(&g_subpage_wx[i].lo, memory_order_relaxed) != 0) continue;
    atomic_store_explicit(&g_subpage_wx[i].hi, hi, memory_order_relaxed);
    if (atomic_compare_exchange_strong(&g_subpage_wx[i].lo, &expected, lo)) {
      return;
    }
  }
}

static void subpage_wx_unregister_range(uintptr_t lo, uintptr_t hi) {
  if (!atomic_load_explicit(&g_subpage_wx_installed, memory_order_acquire) || hi <= lo) return;
  for (int i = 0; i < SUBPAGE_WX_MAX; i++) {
    uintptr_t elo = atomic_load_explicit(&g_subpage_wx[i].lo, memory_order_acquire);
    if (!elo) continue;
    uintptr_t ehi = atomic_load_explicit(&g_subpage_wx[i].hi, memory_order_acquire);
    if (hi <= elo || lo >= ehi) continue;
    if (lo <= elo && hi >= ehi) {
      atomic_store_explicit(&g_subpage_wx[i].lo, 0, memory_order_release);
    } else if (lo <= elo) {
      atomic_store_explicit(&g_subpage_wx[i].lo, hi, memory_order_release);
    } else if (hi >= ehi) {
      atomic_store_explicit(&g_subpage_wx[i].hi, lo, memory_order_release);
    } else {
      atomic_store_explicit(&g_subpage_wx[i].hi, lo, memory_order_release);
      subpage_wx_register(hi, ehi);
    }
  }
}

static int s_munmap(void *addr, size_t len) {
  if (!len) return 0;
  size_t pg = (size_t)getpagesize();
  uintptr_t mask = pg - 1u;
  uintptr_t start = (uintptr_t)addr;
  uintptr_t end = start + len;
  if ((start & mask) == 0 && (end & mask) == 0) {
    subpage_wx_unregister_range(start, end);
    int r = munmap(addr, len);
    if (r < 0) ohos_set_errno(errno);
    return r;
  }
  if ((start & 0xfffu) != 0) {
    ohos_set_errno(EINVAL);
    return -1;
  }
  /* 4KB 子页解除映射：仅解除完全被包含的 16KB 整页，避免误杀同页相邻元数据 */
  uintptr_t inner_lo = (start + mask) & ~mask;
  uintptr_t inner_hi = end & ~mask;
  if (inner_hi > inner_lo) {
    subpage_wx_unregister_range(inner_lo, inner_hi);
    int r = munmap((void *)inner_lo, inner_hi - inner_lo);
    if (r < 0) ohos_set_errno(errno);
    return r;
  }
  return 0;
}
static int s_mprotect(void *addr, size_t len, int prot) {
  if (!len) return 0;
  int hprot = prot & (PROT_READ | PROT_WRITE | PROT_EXEC);
  size_t pg = (size_t)getpagesize();
  uintptr_t mask = pg - 1u;
  uintptr_t start = (uintptr_t)addr;
  uintptr_t end = start + len;
  /* 1) Apple Silicon 无 MAP_JIT 时的 RWX 请求（如微信 libmmv8.so V8 PageAllocator::SetPermissions）：
   *    真 mprotect(RWX) 若遭 EACCES/EPERM，将区间纳入 subpage_wx 并先降为 RW 返回 0，
   *    运行时按 16KB 单页在写入 (RW) 与取指执行 (RX + icache flush) 之间透明切换。 */
  if ((hprot & (PROT_WRITE | PROT_EXEC)) == (PROT_WRITE | PROT_EXEC) && (start & 0xfffu) == 0) {
    uintptr_t lo = start & ~mask;
    uintptr_t hi = (end + mask) & ~mask;
    int r = mprotect((void *)lo, hi - lo, hprot);
    if (r == 0) return 0;
    if (errno == EACCES || errno == EPERM) {
      subpage_wx_register(lo, hi);
      __builtin___clear_cache((char *)lo, (char *)hi);
      int r2 = mprotect((void *)lo, hi - lo, PROT_READ | PROT_WRITE);
      if (r2 < 0) ohos_set_errno(errno);
      return r2;
    }
    ohos_set_errno(errno);
    return -1;
  }
  /* 2) 覆盖 4KB Guest / 16KB Host 亚页与小块 RX/RW 混布（如 Dart FfiCallbackMetadata 按
   *    AlignUp(trampoline, pagesize)=16KB mprotect(RX) 后立刻向编译期硬编码 +0x2000 写 Metadata）：
   *    只要是 <=32KB 的小块 RX 请求，均登记至 subpage_wx，写数据时自动切 RW，取指执行时自动切 RX。 */
  if ((hprot & PROT_EXEC) && !(hprot & PROT_WRITE) && pg == 16384u && len <= 32768u &&
      (start & 0xfffu) == 0) {
    uintptr_t lo = start & ~mask;
    uintptr_t hi = (end + mask) & ~mask;
    __builtin___clear_cache((char *)start, (char *)end);
    subpage_wx_register(lo, hi);
    (void)mprotect((void *)lo, hi - lo, PROT_READ | PROT_WRITE);
    return 0;
  }
  if ((start & mask) == 0 && (end & mask) == 0) {
    if (!(hprot & PROT_EXEC)) subpage_wx_unregister_range(start, end);
    int r = mprotect(addr, len, hprot);
    if (r < 0) ohos_set_errno(errno);
    return r;
  }
  if ((start & 0xfffu) != 0) {
    ohos_set_errno(EINVAL);
    return -1;
  }
  /* Chromium PartitionAlloc (微信 200MB libxwebcore.so 等) 按 4KB 粒度划分 guard/metadata 页：
   * - PROT_NONE 降权：只保护完全被覆盖的 16KB 整页，绝不误杀同 16KB 页内相邻的 4KB 元数据页；
   * - 其余升权 (R/RW/RX)：向下/向上对齐到 16KB 边界调用真 mprotect。 */
  if (hprot == PROT_NONE) {
    uintptr_t inner_lo = (start + mask) & ~mask;
    uintptr_t inner_hi = end & ~mask;
    if (inner_hi > inner_lo) {
      subpage_wx_unregister_range(inner_lo, inner_hi);
      int r = mprotect((void *)inner_lo, inner_hi - inner_lo, PROT_NONE);
      if (r < 0) ohos_set_errno(errno);
      return r;
    }
    return 0;
  }
  uintptr_t lo = start & ~mask;
  uintptr_t hi = (end + mask) & ~mask;
  if (!(hprot & PROT_EXEC)) subpage_wx_unregister_range(lo, hi);
  int r = mprotect((void *)lo, hi - lo, hprot);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_madvise(void *addr, size_t len, int advice) {
  if (!len) return 0;
  if (advice == 4 /* MADV_DONTNEED */ || advice == 8 /* MADV_FREE */) {
    size_t pg = (size_t)getpagesize();
    uintptr_t mask = pg - 1u;
    uintptr_t start = (uintptr_t)addr;
    uintptr_t end = start + len;
    uintptr_t inner_lo = (start + mask) & ~mask;
    uintptr_t inner_hi = end & ~mask;
    if (inner_hi > inner_lo) {
      (void)madvise((void *)inner_lo, inner_hi - inner_lo, MADV_DONTNEED);
    }
  }
  return 0;
}
static int s_pthread_getcpuclockid(pthread_t tid, clockid_t *clock_id) {
  (void)tid;
  if (clock_id) *clock_id = (clockid_t)3; /* Linux CLOCK_THREAD_CPUTIME_ID */
  return 0;
}
static int s_getdtablesize(void) { return 1024; }
static int s_res_init(void) { return 0; }
static int s_sigaltstack(const void *ss, void *old_ss) {
  (void)ss;
  if (old_ss) memset(old_ss, 0, 24);
  return 0;
}
static int s_sched_noop(void) { return 0; }
static int s_pthread_attr_getstack(const void *a, void **addr, size_t *sz) {
  const MuslAttr *ma = (const MuslAttr *)a;
  if (ma && ma->base && ma->stack) {
    if (addr) *addr = ma->base;
    if (sz) *sz = ma->stack;
    return 0;
  }
  pthread_t self = pthread_self();
  size_t s = pthread_get_stacksize_np(self);
  void *top = pthread_get_stackaddr_np(self);
  if (addr) *addr = (top && s) ? ((char *)top - s) : NULL;
  if (sz) *sz = s ? s : (8u * 1024u * 1024u);
  return 0;
}
static int s_pthread_attr_setstack(void *a, void *addr, size_t sz) {
  MuslAttr *ma = (MuslAttr *)a;
  if (ma) {
    ma->base = addr;
    ma->stack = sz;
  }
  return 0;
}
static int s_fpclassifyf(float x) { return fpclassify(x); }
static int s_inotify_init(void) {
  int p[2];
  if (pipe(p) != 0) { ohos_set_errno(errno); return -1; }
  close(p[1]);
  fcntl(p[0], F_SETFL, O_NONBLOCK);
  return p[0];
}
static int s_inotify_init1(int flags) { (void)flags; return s_inotify_init(); }
static int s_inotify_add_watch(int fd, const char *path, uint32_t mask) {
  static _Atomic int g_wd = 1;
  (void)fd; (void)path; (void)mask;
  return atomic_fetch_add(&g_wd, 1);
}
static int s_inotify_rm_watch(int fd, int wd) { (void)fd; (void)wd; return 0; }
static char *s_mkdtemp(char *tmpl) {
  if (!tmpl) { ohos_set_errno(EINVAL); return NULL; }
  char mapped[1024];
  ohos_map_path(tmpl, mapped, sizeof mapped);
  size_t mlen = strlen(mapped), tlen = strlen(tmpl);
  if (!mkdtemp(mapped)) { ohos_set_errno(errno); return NULL; }
  if (tlen >= 6u && mlen >= 6u) memcpy(tmpl + tlen - 6u, mapped + mlen - 6u, 6u);
  return tmpl;
}
static int s_mkstemps(char *tmpl, int suffixlen) {
  if (!tmpl) {
    ohos_set_errno(EINVAL);
    return -1;
  }
  char mapped[1024];
  ohos_map_path(tmpl, mapped, sizeof mapped);
  size_t mlen = strlen(mapped);
  size_t tlen = strlen(tmpl);
  int fd = mkstemps(mapped, suffixlen);
  if (fd < 0) {
    ohos_set_errno(errno);
    return -1;
  }
  /* 回写生成的 6 位随机字符至调用方原模板 */
  if (suffixlen >= 0 && tlen >= (size_t)suffixlen + 6u && mlen >= (size_t)suffixlen + 6u) {
    memcpy(tmpl + tlen - (size_t)suffixlen - 6u, mapped + mlen - (size_t)suffixlen - 6u, 6u);
  }
  return fd;
}
static int s_memfd_create(const char *name, unsigned int flags) {
  (void)name;
  char tmpl[] = "/tmp/.ohos_memfd_XXXXXX";
  int fd = mkstemp(tmpl);
  if (fd < 0) {
    ohos_set_errno(errno);
    return -1;
  }
  unlink(tmpl);
  if (flags & 1u /* MFD_CLOEXEC */) {
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
  }
  return fd;
}
static int s_msync(void *addr, size_t len, int flags) {
  /* Linux: MS_ASYNC=1, MS_INVALIDATE=2, MS_SYNC=4; Darwin: MS_ASYNC=1, MS_INVALIDATE=2, MS_SYNC=0x10 */
  int df = 0;
  if (flags & 1) df |= MS_ASYNC;
  if (flags & 2) df |= MS_INVALIDATE;
  if (flags & 4) df |= MS_SYNC;
  if (!df) df = MS_SYNC;
  int r = msync(addr, len, df);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static char *g_exported_tzname[2];
static long g_exported_timezone;
static int g_exported_daylight;
static void s_tzset(void) {
  tzset();
  if (tzname[0]) g_exported_tzname[0] = tzname[0];
  if (tzname[1]) g_exported_tzname[1] = tzname[1];
  g_exported_timezone = timezone;
  g_exported_daylight = daylight;
}
static ssize_t s_getrandom(void *buf, size_t len, unsigned flags) {
  (void)flags;
  arc4random_buf(buf, len);
  return (ssize_t)len;
}
static int s_getentropy(void *buf, size_t len) {
  if (!buf || len > 256) {
    ohos_set_errno(EIO);
    return -1;
  }
  arc4random_buf(buf, len);
  return 0;
}
static ssize_t s_copy_file_range(int fd_in, off_t *off_in, int fd_out, off_t *off_out,
                                 size_t len, unsigned int flags) {
  (void)flags;
  if (len == 0) return 0;
  char buf[16384];
  size_t total = 0;
  while (total < len) {
    size_t chunk = len - total;
    if (chunk > sizeof buf) chunk = sizeof buf;
    ssize_t nr = off_in ? pread(fd_in, buf, chunk, *off_in) : read(fd_in, buf, chunk);
    if (nr < 0) {
      if (total > 0) break;
      ohos_set_errno(errno);
      return -1;
    }
    if (nr == 0) break;
    if (off_in) *off_in += nr;
    size_t written = 0;
    while (written < (size_t)nr) {
      ssize_t nw = off_out ? pwrite(fd_out, buf + written, (size_t)nr - written, *off_out)
                           : write(fd_out, buf + written, (size_t)nr - written);
      if (nw < 0) {
        if (total + written > 0) return (ssize_t)(total + written);
        ohos_set_errno(errno);
        return -1;
      }
      if (off_out) *off_out += nw;
      written += (size_t)nw;
    }
    total += written;
  }
  return (ssize_t)total;
}
static ssize_t s_splice(int fd_in, off_t *off_in, int fd_out, off_t *off_out,
                        size_t len, unsigned int flags) {
  return s_copy_file_range(fd_in, off_in, fd_out, off_out, len, flags);
}
static int s_backtrace(void **buf, int size) {
  if (!buf || size <= 0) return 0;
  return backtrace(buf, size);
}
static char **s_backtrace_symbols(void *const *buf, int size) {
  if (!buf || size <= 0) return NULL;
  return backtrace_symbols(buf, size);
}
static void s_backtrace_symbols_fd(void *const *buf, int size, int fd) {
  if (!buf || size <= 0) return;
  backtrace_symbols_fd(buf, size, fd);
}

/* POSIX regex_t 装箱桥接（musl 64B regex_t vs Darwin 32B regex_t，且 REG_NEWLINE/REG_NOSUB 位相反！） */
typedef struct {
  size_t re_nsub;
  void *opaque;
  void *pad[4];
  size_t nsub2;
  char pad2;
} MuslRegex;
_Static_assert(sizeof(MuslRegex) == 64, "musl regex_t size");

static int s_regcomp(MuslRegex *preg, const char *pattern, int cflags) {
  if (!preg || !pattern) return REG_BADPAT;
  memset(preg, 0, sizeof *preg);
  regex_t *host = calloc(1, sizeof *host);
  if (!host) return REG_ESPACE;
  int dflags = 0;
  if (cflags & 1) dflags |= REG_EXTENDED;
  if (cflags & 2) dflags |= REG_ICASE;
  if (cflags & 4) dflags |= REG_NEWLINE; /* musl REG_NEWLINE=4 -> Darwin 8 */
  if (cflags & 8) dflags |= REG_NOSUB;   /* musl REG_NOSUB=8 -> Darwin 4 */
  int r = regcomp(host, pattern, dflags);
  if (r != 0) {
    free(host);
    return r;
  }
  preg->re_nsub = host->re_nsub;
  preg->opaque = host;
  return 0;
}
static int s_regexec(const MuslRegex *preg, const char *str, size_t nmatch, regmatch_t *pmatch, int eflags) {
  if (!preg || !preg->opaque || !str) return REG_NOMATCH;
  int df = 0;
  if (eflags & 1) df |= REG_NOTBOL;
  if (eflags & 2) df |= REG_NOTEOL;
  return regexec((const regex_t *)preg->opaque, str, nmatch, pmatch, df);
}
static void s_regfree(MuslRegex *preg) {
  if (!preg || !preg->opaque) return;
  regfree((regex_t *)preg->opaque);
  free(preg->opaque);
  preg->opaque = NULL;
}
static size_t s_regerror(int errcode, const MuslRegex *preg, char *errbuf, size_t errbuf_size) {
  return regerror(errcode, (preg && preg->opaque) ? (const regex_t *)preg->opaque : NULL, errbuf, errbuf_size);
}

typedef struct { char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65]; } LinuxUtsname;
static int s_uname(LinuxUtsname *u) {
  memset(u, 0, sizeof *u);
  strlcpy(u->sysname, "Linux", sizeof u->sysname);
  strlcpy(u->nodename, "harmonyos", sizeof u->nodename);
  strlcpy(u->release, "6.6.0-hapsim", sizeof u->release);
  strlcpy(u->version, "#1 SMP PREEMPT", sizeof u->version);
  strlcpy(u->machine, "aarch64", sizeof u->machine);
  strlcpy(u->domainname, "(none)", sizeof u->domainname);
  return 0;
}

static long s_syscall(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
  long r = ohos_linux_syscall(nr, a0, a1, a2, a3, a4, a5);
  if (r >= 0 || r < -4095) return r;
  ohos_set_errno(ohos_errno_to_host((int)-r));
  return -1;
}

static int s_prctl(int option, long a2, long a3, long a4, long a5) {
  (void)a3; (void)a4; (void)a5;
  if (option == 15 /* PR_SET_NAME */ && a2) {
    char name[16];
    strlcpy(name, (const char *)(uintptr_t)a2, sizeof name);
    pthread_setname_np(name);
    return 0;
  }
  if (option == 16 /* PR_GET_NAME */ && a2) {
    pthread_getname_np(pthread_self(), (char *)(uintptr_t)a2, 16);
    return 0;
  }
  return 0;
}

/* --------------------------------------------------------------------------
 * 6. CRT / 栈保护 / 断言 / locale / 128-bit long double / libboundscheck / dl*
 * -------------------------------------------------------------------------- */
static uint64_t g_exported_stack_guard = 0;
static FILE *g_exported_stdin = NULL;
static FILE *g_exported_stdout = NULL;
static FILE *g_exported_stderr = NULL;

static void s_stack_chk_fail(void) {
  uintptr_t pc = (uintptr_t)__builtin_return_address(0) - 4;
  OhosElfModule *m = ohos_elf_module_for_addr((const void *)pc);
  if (m) fprintf(stderr, "[hapsim-elf] stack smashing detected in %s+0x%lx\n", m->name, (unsigned long)(pc - m->base));
  else fprintf(stderr, "[hapsim-elf] stack smashing detected\n");
  abort();
}

static void s_assert_fail(const char *expr, const char *file, int line, const char *func) {
  fprintf(stderr, "[hapsim-elf] assertion failed: %s (%s:%d in %s)\n",
          expr ? expr : "?", file ? file : "?", line, func ? func : "?");
  abort();
}

static void s_set_fatal_message(const char *msg) {
  fprintf(stderr, "[hapsim-elf] fatal: %s\n", msg ? msg : "(null)");
}

static int s_cxa_atexit(void (*fn)(void *), void *arg, void *dso) { (void)fn; (void)arg; (void)dso; return 0; }
static void s_cxa_finalize(void *dso) { (void)dso; }
static int s_cxa_thread_atexit_impl(void (*fn)(void *), void *arg, void *dso) { (void)fn; (void)arg; (void)dso; return 0; }
static void s_at_fini(void *p) { (void)p; }
static void s_register_frame_info(void *a, void *b) { (void)a; (void)b; }
static void s_deregister_frame_info(void *a) { (void)a; }
static size_t s_ctype_get_mb_cur_max(void) { return 4; }
static size_t s_malloc_usable_size(const void *p) { return p ? malloc_size(p) : 0; }
static uint64_t g_musl_libc_globals[64];
static uint64_t s_fdsan_create_owner_tag(int type, uint64_t tag) { return ((uint64_t)(unsigned)type << 56) | (tag & 0x00ffffffffffffffULL); }
static void s_fdsan_exchange_owner_tag(int fd, uint64_t expected, uint64_t new_tag) { (void)fd; (void)expected; (void)new_tag; }
static int s_fdsan_close_with_tag(int fd, uint64_t tag) { (void)tag; return ohos_events_close(fd); }
static uint64_t s_fdsan_get_owner_tag(int fd) { (void)fd; return 0; }
static _Atomic int g_fdsan_err_level = 0;
static int s_fdsan_set_error_level(int new_level) { return atomic_exchange(&g_fdsan_err_level, new_level); }
static int s_fdsan_get_error_level(void) { return atomic_load(&g_fdsan_err_level); }
typedef struct OhosPtcb {
  void (*f)(void *);
  void *x;
  struct OhosPtcb *next;
} OhosPtcb;
static __thread OhosPtcb *t_ptcb_head = NULL;
static void s_pthread_cleanup_push(OhosPtcb *cb, void (*f)(void *), void *x) {
  if (!cb) return;
  cb->f = f;
  cb->x = x;
  cb->next = t_ptcb_head;
  t_ptcb_head = cb;
}
static void s_pthread_cleanup_pop(OhosPtcb *cb, int run) {
  if (!cb) return;
  t_ptcb_head = cb->next;
  if (run && cb->f) cb->f(cb->x);
}

static int s_pthread_gettid_np(pthread_t t) {
  if ((pthread_equal(t, pthread_self()) && pthread_main_np() != 0) ||
      (atomic_load(&g_main_pthread_set) && pthread_equal(t, g_main_pthread))) {
    return (int)getpid();
  }
  uint64_t tid = 0;
  return pthread_threadid_np(t, &tid) == 0 ? (int)tid : -1;
}

/* process_vm_readv / process_vm_writev（基于 Mach mach_vm_read_overwrite 安全探测同进程内存可读性，绝不触发 SIGSEGV） */
static ssize_t s_process_vm_readv(pid_t pid, const struct iovec *liov, unsigned long liovcnt,
                                  const struct iovec *riov, unsigned long riovcnt, unsigned long flags) {
  if (flags != 0) { ohos_set_errno(EINVAL); return -1; }
  if (pid != 0 && pid != getpid()) { ohos_set_errno(EPERM); return -1; }
  if (liovcnt == 0 || riovcnt == 0) return 0;
  if (!liov || !riov) { ohos_set_errno(EFAULT); return -1; }
  size_t total = 0;
  unsigned long li = 0, ri = 0;
  size_t loff = 0, roff = 0;
  while (li < liovcnt && ri < riovcnt) {
    if (loff >= liov[li].iov_len) { li++; loff = 0; continue; }
    if (roff >= riov[ri].iov_len) { ri++; roff = 0; continue; }
    size_t lrem = liov[li].iov_len - loff;
    size_t rrem = riov[ri].iov_len - roff;
    size_t chunk = lrem < rrem ? lrem : rrem;
    mach_vm_address_t raddr = (mach_vm_address_t)((uintptr_t)riov[ri].iov_base + roff);
    mach_vm_address_t laddr = (mach_vm_address_t)((uintptr_t)liov[li].iov_base + loff);
    mach_vm_size_t out_sz = 0;
    kern_return_t kr = mach_vm_read_overwrite(mach_task_self(), raddr, (mach_vm_size_t)chunk, laddr, &out_sz);
    if (kr != KERN_SUCCESS || out_sz == 0) {
      if (total > 0) return (ssize_t)total;
      ohos_set_errno(EFAULT);
      return -1;
    }
    total += (size_t)out_sz;
    loff += (size_t)out_sz;
    roff += (size_t)out_sz;
  }
  return (ssize_t)total;
}

static ssize_t s_process_vm_writev(pid_t pid, const struct iovec *liov, unsigned long liovcnt,
                                   const struct iovec *riov, unsigned long riovcnt, unsigned long flags) {
  if (flags != 0) { ohos_set_errno(EINVAL); return -1; }
  if (pid != 0 && pid != getpid()) { ohos_set_errno(EPERM); return -1; }
  if (liovcnt == 0 || riovcnt == 0) return 0;
  if (!liov || !riov) { ohos_set_errno(EFAULT); return -1; }
  size_t total = 0;
  unsigned long li = 0, ri = 0;
  size_t loff = 0, roff = 0;
  while (li < liovcnt && ri < riovcnt) {
    if (loff >= liov[li].iov_len) { li++; loff = 0; continue; }
    if (roff >= riov[ri].iov_len) { ri++; roff = 0; continue; }
    size_t lrem = liov[li].iov_len - loff;
    size_t rrem = riov[ri].iov_len - roff;
    size_t chunk = lrem < rrem ? lrem : rrem;
    mach_vm_address_t raddr = (mach_vm_address_t)((uintptr_t)riov[ri].iov_base + roff);
    vm_offset_t laddr = (vm_offset_t)((uintptr_t)liov[li].iov_base + loff);
    kern_return_t kr = mach_vm_write(mach_task_self(), raddr, laddr, (mach_msg_type_number_t)chunk);
    if (kr != KERN_SUCCESS) {
      if (total > 0) return (ssize_t)total;
      ohos_set_errno(EFAULT);
      return -1;
    }
    total += chunk;
    loff += chunk;
    roff += chunk;
  }
  return (ssize_t)total;
}
static void s_dlns_init(void *ns, const char *name) {
  if (ns && name) strlcpy((char *)ns, name, 256);
}
static int s_dlns_create(void *ns, const char *lib_path) {
  (void)ns;
  if (lib_path && lib_path[0]) ohos_elf_add_search_dir(lib_path);
  return 0;
}
static int s_dlns_get(const char *name, void *ns) {
  if (ns && name) strlcpy((char *)ns, name, 256);
  return 0;
}
static void *s_dlopen_ns(void *ns, const char *libname, int flags) {
  (void)ns;
  return ohos_elf_dlopen(libname, flags);
}

/* locale 适配（libc++_shared.so 重度依赖） */
static locale_t g_c_locale = NULL;
static locale_t safe_loc(locale_t l) {
  if (!g_c_locale) g_c_locale = newlocale(LC_ALL_MASK, "C", NULL);
  if (!l || l == LC_GLOBAL_LOCALE || (uintptr_t)l == (uintptr_t)-1) return g_c_locale;
  return l;
}
static locale_t s_newlocale(int mask, const char *name, locale_t base) {
  (void)mask;
  const char *n = (!name || !name[0] || !strcmp(name, "C.UTF-8")) ? "C" : name;
  locale_t l = newlocale(LC_ALL_MASK, n, base ? safe_loc(base) : NULL);
  return l ? l : safe_loc(NULL);
}
static void s_freelocale(locale_t l) {
  if (l && l != g_c_locale && l != LC_GLOBAL_LOCALE && (uintptr_t)l != (uintptr_t)-1) freelocale(l);
}
static locale_t s_uselocale(locale_t l) {
  if (!l) return uselocale(NULL);
  return uselocale(safe_loc(l));
}
static char *s_setlocale(int cat, const char *name) {
  (void)cat;
  if (name && name[0] && strcmp(name, "C") && strcmp(name, "C.UTF-8") && strcmp(name, "POSIX")) return NULL;
  return "C.UTF-8";
}
static int s_isdigit_l(int c, locale_t l) { return isdigit_l(c, safe_loc(l)); }
static int s_islower_l(int c, locale_t l) { return islower_l(c, safe_loc(l)); }
static int s_isupper_l(int c, locale_t l) { return isupper_l(c, safe_loc(l)); }
static int s_isxdigit_l(int c, locale_t l) { return isxdigit_l(c, safe_loc(l)); }
static int s_tolower_l(int c, locale_t l) { return tolower_l(c, safe_loc(l)); }
static int s_toupper_l(int c, locale_t l) { return toupper_l(c, safe_loc(l)); }
static int s_iswalpha_l(wint_t c, locale_t l) { return iswalpha_l(c, safe_loc(l)); }
static int s_iswblank_l(wint_t c, locale_t l) { return iswblank_l(c, safe_loc(l)); }
static int s_iswcntrl_l(wint_t c, locale_t l) { return iswcntrl_l(c, safe_loc(l)); }
static int s_iswdigit_l(wint_t c, locale_t l) { return iswdigit_l(c, safe_loc(l)); }
static int s_iswlower_l(wint_t c, locale_t l) { return iswlower_l(c, safe_loc(l)); }
static int s_iswprint_l(wint_t c, locale_t l) { return iswprint_l(c, safe_loc(l)); }
static int s_iswpunct_l(wint_t c, locale_t l) { return iswpunct_l(c, safe_loc(l)); }
static int s_iswspace_l(wint_t c, locale_t l) { return iswspace_l(c, safe_loc(l)); }
static int s_iswupper_l(wint_t c, locale_t l) { return iswupper_l(c, safe_loc(l)); }
static int s_iswxdigit_l(wint_t c, locale_t l) { return iswxdigit_l(c, safe_loc(l)); }
static wint_t s_towlower_l(wint_t c, locale_t l) { return towlower_l(c, safe_loc(l)); }
static wint_t s_towupper_l(wint_t c, locale_t l) { return towupper_l(c, safe_loc(l)); }
static double s_strtod_l(const char *s, char **e, locale_t l) { return strtod_l(s, e, safe_loc(l)); }
static float s_strtof_l(const char *s, char **e, locale_t l) { return strtof_l(s, e, safe_loc(l)); }
static int s_strcoll_l(const char *a, const char *b, locale_t l) { return strcoll_l(a, b, safe_loc(l)); }
static size_t s_strxfrm_l(char *d, const char *s, size_t n, locale_t l) { return strxfrm_l(d, s, n, safe_loc(l)); }
static size_t s_strftime_l(char *b, size_t n, const char *f, const struct tm *tm, locale_t l) { return strftime_l(b, n, f, tm, safe_loc(l)); }
static int s_wcscoll_l(const wchar_t *a, const wchar_t *b, locale_t l) { return wcscoll_l(a, b, safe_loc(l)); }
static size_t s_wcsxfrm_l(wchar_t *d, const wchar_t *s, size_t n, locale_t l) { return wcsxfrm_l(d, s, n, safe_loc(l)); }

/* ARM64 Linux long double (IEEE 754 binary128，通过 q0 返回) */
typedef uint64_t f128_q0 __attribute__((vector_size(16)));
static f128_q0 double_to_f128(double d) {
  uint64_t bits = 0;
  memcpy(&bits, &d, 8);
  uint64_t sign = (bits >> 63) << 63;
  uint64_t exp = (bits >> 52) & 0x7ffULL;
  uint64_t frac = bits & ((1ULL << 52) - 1);
  uint64_t hi = 0, lo = 0;
  if (exp == 0) {
    hi = sign; /* +/-0（次正规化简化处理） */
  } else if (exp == 0x7ffULL) {
    hi = sign | (0x7fffULL << 48) | (frac >> 4);
    lo = frac << 60;
  } else {
    uint64_t exp128 = exp - 1023ULL + 16383ULL;
    hi = sign | (exp128 << 48) | (frac >> 4);
    lo = frac << 60;
  }
  f128_q0 res = {lo, hi};
  return res;
}
static double f128_to_double(f128_q0 v) {
  uint64_t lo = v[0], hi = v[1];
  uint64_t sign = (hi >> 63) << 63;
  int64_t exp128 = (int64_t)((hi >> 48) & 0x7fffULL);
  uint64_t frac_hi = hi & ((1ULL << 48) - 1);
  uint64_t bits = 0;
  if (exp128 == 0) {
    bits = sign;
  } else if (exp128 == 0x7fff) {
    bits = sign | (0x7ffULL << 52) | (frac_hi << 4) | (lo >> 60);
  } else {
    int64_t exp64 = exp128 - 16383 + 1023;
    if (exp64 <= 0) {
      bits = sign;
    } else if (exp64 >= 0x7ff) {
      bits = sign | (0x7ffULL << 52);
    } else {
      bits = sign | ((uint64_t)exp64 << 52) | (frac_hi << 4) | (lo >> 60);
    }
  }
  double out = 0.0;
  memcpy(&out, &bits, 8);
  return out;
}
static f128_q0 s_strtold(const char *s, char **e) { return double_to_f128(strtod(s, e)); }
static f128_q0 s_strtold_l(const char *s, char **e, locale_t l) { return double_to_f128(strtod_l(s, e, safe_loc(l))); }
static f128_q0 s_wcstold(const wchar_t *s, wchar_t **e) { return double_to_f128(wcstod(s, e)); }
static long s_lroundl(f128_q0 x) { return lround(f128_to_double(x)); }
static long long s_llroundl(f128_q0 x) { return llround(f128_to_double(x)); }
static f128_q0 s_roundl(f128_q0 x) { return double_to_f128(round(f128_to_double(x))); }
static f128_q0 s_floorl(f128_q0 x) { return double_to_f128(floor(f128_to_double(x))); }
static f128_q0 s_ceill(f128_q0 x) { return double_to_f128(ceil(f128_to_double(x))); }
static f128_q0 s_truncl(f128_q0 x) { return double_to_f128(trunc(f128_to_double(x))); }
static f128_q0 s_frexpl(f128_q0 x, int *exp) { return double_to_f128(frexp(f128_to_double(x), exp)); }
static f128_q0 s_ldexpl(f128_q0 x, int exp) { return double_to_f128(ldexp(f128_to_double(x), exp)); }
static f128_q0 s_sqrtl(f128_q0 x) { return double_to_f128(sqrt(f128_to_double(x))); }

/* 精确 AAPCS64 musl 312B sigjmp_buf/jmp_buf 兼容 setjmp/longjmp/sigsetjmp/siglongjmp
 * musl aarch64 布局：__jb[22] (0..175, 用前 168B), __fl (176..183), __ss[16] (184..311) */
__attribute__((visibility("hidden"), used)) void ohos_sigsetjmp_save_mask(void *env) {
  sigset_t cur = 0;
  pthread_sigmask(SIG_SETMASK, NULL, &cur);
  uint32_t m = (uint32_t)cur;
  memcpy((char *)env + 184, &m, sizeof m);
}

__asm__(
    ".text\n"
    ".p2align 2\n"
    "_ohos_setjmp_asm:\n"
    "Lohos_setjmp_body:\n"
    "  stp x19, x20, [x0, #0]\n"
    "  stp x21, x22, [x0, #16]\n"
    "  stp x23, x24, [x0, #32]\n"
    "  stp x25, x26, [x0, #48]\n"
    "  stp x27, x28, [x0, #64]\n"
    "  stp x29, x30, [x0, #80]\n"
    "  mov x2, sp\n"
    "  str x2, [x0, #96]\n"
    "  stp d8, d9, [x0, #104]\n"
    "  stp d10, d11, [x0, #120]\n"
    "  stp d12, d13, [x0, #136]\n"
    "  stp d14, d15, [x0, #152]\n"
    "  mov x0, #0\n"
    "  ret\n"
    ".p2align 2\n"
    "_ohos_sigsetjmp_asm:\n"
    "  sxtw x2, w1\n"
    "  str x2, [x0, #176]\n"
    "  cbz w1, Lohos_setjmp_body\n"
    "  stp x19, x20, [x0, #0]\n"
    "  stp x21, x22, [x0, #16]\n"
    "  stp x23, x24, [x0, #32]\n"
    "  stp x25, x26, [x0, #48]\n"
    "  stp x27, x28, [x0, #64]\n"
    "  stp x29, x30, [x0, #80]\n"
    "  mov x2, sp\n"
    "  str x2, [x0, #96]\n"
    "  stp d8, d9, [x0, #104]\n"
    "  stp d10, d11, [x0, #120]\n"
    "  stp d12, d13, [x0, #136]\n"
    "  stp d14, d15, [x0, #152]\n"
    "  stp x29, x30, [sp, #-16]!\n"
    "  bl _ohos_sigsetjmp_save_mask\n"
    "  ldp x29, x30, [sp], #16\n"
    "  mov x0, #0\n"
    "  ret\n"
    ".p2align 2\n"
    "_ohos_longjmp_asm:\n"
    "  ldp x19, x20, [x0, #0]\n"
    "  ldp x21, x22, [x0, #16]\n"
    "  ldp x23, x24, [x0, #32]\n"
    "  ldp x25, x26, [x0, #48]\n"
    "  ldp x27, x28, [x0, #64]\n"
    "  ldp x29, x30, [x0, #80]\n"
    "  ldr x2, [x0, #96]\n"
    "  mov sp, x2\n"
    "  ldp d8, d9, [x0, #104]\n"
    "  ldp d10, d11, [x0, #120]\n"
    "  ldp d12, d13, [x0, #136]\n"
    "  ldp d14, d15, [x0, #152]\n"
    "  cmp w1, #0\n"
    "  cinc w0, w1, eq\n"
    "  ret\n");
extern int ohos_setjmp_asm(void *env);
extern int ohos_sigsetjmp_asm(void *env, int savemask);
extern void ohos_longjmp_asm(void *env, int val);

static void s_siglongjmp(void *env, int val) {
  if (env) {
    uint64_t fl = 0;
    memcpy(&fl, (char *)env + 176, sizeof fl);
    if (fl) {
      uint32_t m = 0;
      memcpy(&m, (char *)env + 184, sizeof m);
      sigset_t dmask = (sigset_t)m;
      pthread_sigmask(SIG_SETMASK, &dmask, NULL);
    }
  }
  ohos_longjmp_asm(env, val);
}

/* Linux/musl struct rusage (144B, 64-bit timeval) <-> Darwin struct rusage */
typedef struct {
  int64_t utime_sec, utime_usec;
  int64_t stime_sec, stime_usec;
  long ru_maxrss, ru_ixrss, ru_idrss, ru_isrss;
  long ru_minflt, ru_majflt, ru_nswap, ru_inblock, ru_oublock;
  long ru_msgsnd, ru_msgrcv, ru_nsignals, ru_nvcsw, ru_nivcsw;
} LinuxRusage;

static int s_getrusage(int who, LinuxRusage *out) {
  int dwho = (who == 0) ? RUSAGE_SELF : (who == -1 ? RUSAGE_CHILDREN : RUSAGE_SELF);
  struct rusage hr;
  if (getrusage(dwho, &hr) != 0) { ohos_set_errno(errno); return -1; }
  if (out) {
    out->utime_sec = hr.ru_utime.tv_sec;
    out->utime_usec = hr.ru_utime.tv_usec;
    out->stime_sec = hr.ru_stime.tv_sec;
    out->stime_usec = hr.ru_stime.tv_usec;
    out->ru_maxrss = hr.ru_maxrss / 1024; /* Darwin bytes -> Linux KiB */
    out->ru_ixrss = hr.ru_ixrss;
    out->ru_idrss = hr.ru_idrss;
    out->ru_isrss = hr.ru_isrss;
    out->ru_minflt = hr.ru_minflt;
    out->ru_majflt = hr.ru_majflt;
    out->ru_nswap = hr.ru_nswap;
    out->ru_inblock = hr.ru_inblock;
    out->ru_oublock = hr.ru_oublock;
    out->ru_msgsnd = hr.ru_msgsnd;
    out->ru_msgrcv = hr.ru_msgrcv;
    out->ru_nsignals = hr.ru_nsignals;
    out->ru_nvcsw = hr.ru_nvcsw;
    out->ru_nivcsw = hr.ru_nivcsw;
  }
  return 0;
}

static void *s_mremap(void *old_addr, size_t old_sz, size_t new_sz, int flags, ...) {
  (void)flags;
  if (new_sz == 0) { ohos_set_errno(EINVAL); return MAP_FAILED; }
  void *n = mmap(NULL, new_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (n == MAP_FAILED) { ohos_set_errno(errno); return MAP_FAILED; }
  size_t cp = old_sz < new_sz ? old_sz : new_sz;
  if (old_addr && cp > 0) memcpy(n, old_addr, cp);
  if (old_addr && old_sz > 0) munmap(old_addr, old_sz);
  return n;
}

static int s_futimens(int fd, const struct timespec times[2]) {
  int r = futimens(fd, times);
  if (r < 0) ohos_set_errno(errno);
  return r;
}

static int s_uncompress2(unsigned char *dest, unsigned long *destLen,
                         const unsigned char *source, unsigned long *sourceLen) {
  static _Atomic(void *) zh = NULL;
  void *h = atomic_load(&zh);
  if (!h) { h = dlopen("/usr/lib/libz.1.dylib", RTLD_LAZY | RTLD_LOCAL); atomic_store(&zh, h); }
  if (!h || !sourceLen) return -2;
  int (*fn2)(unsigned char *, unsigned long *, const unsigned char *, unsigned long *) =
      (int (*)(unsigned char *, unsigned long *, const unsigned char *, unsigned long *))dlsym(h, "uncompress2");
  if (fn2) return fn2(dest, destLen, source, sourceLen);
  int (*fn1)(unsigned char *, unsigned long *, const unsigned char *, unsigned long) =
      (int (*)(unsigned char *, unsigned long *, const unsigned char *, unsigned long))dlsym(h, "uncompress");
  return fn1 ? fn1(dest, destLen, source, *sourceLen) : -2;
}

static void *s_iconv_open(const char *tocode, const char *fromcode) {
  if (!tocode || !fromcode) { ohos_set_errno(EINVAL); return (void *)-1; }
  static _Atomic(void *) ih = NULL;
  void *h = atomic_load(&ih);
  if (!h) { h = dlopen("/usr/lib/libiconv.2.dylib", RTLD_LAZY | RTLD_LOCAL); atomic_store(&ih, h); }
  void *(*fn)(const char *, const char *) = h ? (void *(*)(const char *, const char *))dlsym(h, "iconv_open") : NULL;
  void *res = fn ? fn(tocode, fromcode) : (void *)-1;
  if (res == (void *)-1) ohos_set_errno(errno ? errno : EINVAL);
  return res;
}
static size_t s_iconv(void *cd, char **inbuf, size_t *inleft, char **outbuf, size_t *outleft) {
  if (!cd || cd == (void *)-1) { ohos_set_errno(EBADF); return (size_t)-1; }
  static _Atomic(void *) ih = NULL;
  void *h = atomic_load(&ih);
  if (!h) { h = dlopen("/usr/lib/libiconv.2.dylib", RTLD_LAZY | RTLD_LOCAL); atomic_store(&ih, h); }
  size_t (*fn)(void *, char **, size_t *, char **, size_t *) =
      h ? (size_t (*)(void *, char **, size_t *, char **, size_t *))dlsym(h, "iconv") : NULL;
  size_t r = fn ? fn(cd, inbuf, inleft, outbuf, outleft) : (size_t)-1;
  if (r == (size_t)-1) ohos_set_errno(errno ? errno : EINVAL);
  return r;
}
static int s_iconv_close(void *cd) {
  if (!cd || cd == (void *)-1) return 0;
  static _Atomic(void *) ih = NULL;
  void *h = atomic_load(&ih);
  if (!h) { h = dlopen("/usr/lib/libiconv.2.dylib", RTLD_LAZY | RTLD_LOCAL); atomic_store(&ih, h); }
  int (*fn)(void *) = h ? (int (*)(void *))dlsym(h, "iconv_close") : NULL;
  return fn ? fn(cd) : 0;
}
static FILE *s_freopen(const char *path, const char *mode, FILE *stream) {
  if (!path) return freopen(NULL, mode, stream);
  char mapped[1200];
  ohos_map_path(path, mapped, sizeof mapped);
  FILE *f = freopen(mapped, mode, stream);
  if (!f) ohos_set_errno(errno);
  return f;
}

static void s_gcov_noop(void) {}
static int s_pthread_getschedparam(pthread_t t, int *policy, struct sched_param *param) {
  return ohos_errno_to_linux(pthread_getschedparam(t, policy, param));
}
static int s_pthread_setschedparam(pthread_t t, int policy, const struct sched_param *param) {
  return ohos_errno_to_linux(pthread_setschedparam(t, policy, param));
}

static char *g_exported_progname = "hapsim";
static void *g_exported_dso_handle = NULL;
static char *g_exported_tzname[2] = {"CST", "CST"};
static long g_exported_timezone = -28800;
static int g_exported_daylight = 0;

static int s_strerror_r(int errnum, char *buf, size_t len) {
  int saved = errno;
  char text[256];
  if (strerror_r(ohos_errno_to_host(errnum), text, sizeof text) != 0) {
    snprintf(text, sizeof text, "Unknown error %d", errnum);
  }
  errno = saved;
  if (!buf || !len) return ERANGE;
  size_t n = strlen(text);
  strlcpy(buf, text, len);
  return n >= len ? ERANGE : 0;
}

static char *s_strerror(int errnum) { return strerror(ohos_errno_to_host(errnum)); }
static void s_sincos(double x, double *s, double *c) { *s = sin(x); *c = cos(x); }
static void s_sincosf(float x, float *s, float *c) { *s = sinf(x); *c = cosf(x); }

/* libboundscheck.so 安全内存/字符串函数（242 个鸿蒙大厂 .so 导入） */
static int s_memcpy_s(void *dst, size_t destMax, const void *src, size_t count) {
  if (!dst || !src || count > destMax) return EINVAL;
  memcpy(dst, src, count);
  return 0;
}
static int s_memmove_s(void *dst, size_t destMax, const void *src, size_t count) {
  if (!dst || !src || count > destMax) return EINVAL;
  memmove(dst, src, count);
  return 0;
}
static int s_memset_s(void *dst, size_t destMax, int c, size_t count) {
  if (!dst || count > destMax) return EINVAL;
  memset(dst, c, count);
  return 0;
}
static int s_strcpy_s(char *dst, size_t destMax, const char *src) {
  if (!dst || !src || destMax == 0) return EINVAL;
  size_t len = strlen(src);
  if (len >= destMax) { dst[0] = '\0'; return ERANGE; }
  memcpy(dst, src, len + 1);
  return 0;
}
static int s_strncpy_s(char *dst, size_t destMax, const char *src, size_t count) {
  if (!dst || !src || destMax == 0) return EINVAL;
  size_t len = strnlen(src, count);
  if (len >= destMax) { dst[0] = '\0'; return ERANGE; }
  memcpy(dst, src, len);
  dst[len] = '\0';
  return 0;
}
static int s_strcat_s(char *dst, size_t destMax, const char *src) {
  if (!dst || !src || destMax == 0) return EINVAL;
  size_t dlen = strnlen(dst, destMax), slen = strlen(src);
  if (dlen + slen >= destMax) { dst[0] = '\0'; return ERANGE; }
  memcpy(dst + dlen, src, slen + 1);
  return 0;
}
static int s_strncat_s(char *dst, size_t destMax, const char *src, size_t count) {
  if (!dst || !src || destMax == 0) return EINVAL;
  size_t dlen = strnlen(dst, destMax), slen = strnlen(src, count);
  if (dlen + slen >= destMax) { dst[0] = '\0'; return ERANGE; }
  memcpy(dst + dlen, src, slen);
  dst[dlen + slen] = '\0';
  return 0;
}

/* musl/OHOS fortify & 常见 POSIX 补充 */
static size_t s_strlen_chk(const char *s, size_t maxlen) {
  (void)maxlen;
  return s ? strlen(s) : 0;
}
static int s_fd_chk(int fd) { return fd; }
static void *s_memcpy_chk(void *d, const void *s, size_t n, size_t dl) {
  (void)dl;
  return memcpy(d, s, n);
}
static void *s_memmove_chk(void *d, const void *s, size_t n, size_t dl) {
  (void)dl;
  return memmove(d, s, n);
}
static void *s_memset_chk(void *d, int c, size_t n, size_t dl) {
  (void)dl;
  return memset(d, c, n);
}
/* 超长宿主机预览沙箱路径折叠：
 * 鸿蒙真机沙箱前缀 /data/storage/el2/ 仅 18 字节，但宿主机全路径长达 90+ 字节，
 * 大麦 libefs-reporter.so OhosHttpUtils::Post 将文件路径直接 strcpy 到 128B 栈字段
 * Rcp_MultipartFormFieldValue.filePath[128] 时会越界踩碎 stack canary。
 * 仅对 src[0]=='/' 且长度 >=120 且含 /.idea/previewer/el{1,2}/ 的极罕见路径创建/折叠为短路径。 */
static _Atomic uint32_t g_short_link_seq = 0;
static const char *ohos_shorten_sandbox_path(const char *s, char *buf, size_t cap) {
  if (__builtin_expect(!s || s[0] != '/', 1)) return s;
  size_t len = strlen(s);
  if (__builtin_expect(len < 120, 1)) return s;
  const char *mark = strstr(s, "/.idea/previewer/el2/");
  const char *el = "el2";
  if (!mark) {
    mark = strstr(s, "/.idea/previewer/el1/");
    el = "el1";
  }
  if (!mark) return s;
  const char *rest = mark + 21; /* strlen("/.idea/previewer/elX/") */
  int n = snprintf(buf, cap, "/data/storage/%s/%s", el, rest);
  if (n > 0 && (size_t)n < 118 && (size_t)n < cap) {
    /* 验证 ohos_map_path 能无损还原回原文件，否则使用短 symlink 供宿主/ELF 直接访问 */
    char back[1024];
    if (ohos_map_path(buf, back, sizeof back) && strcmp(back, s) == 0) {
      return buf;
    }
  }
  char dir[64];
  snprintf(dir, sizeof dir, "/tmp/hp_%u_%u", (unsigned)getuid(), (unsigned)getpid());
  (void)mkdir(dir, 0700);
  uint32_t seq = atomic_fetch_add(&g_short_link_seq, 1u) % 512u;
  int ln = snprintf(buf, cap, "%s/f%u", dir, seq);
  if (ln > 0 && (size_t)ln < cap) {
    (void)unlink(buf);
    if (symlink(s, buf) == 0) return buf;
  }
  return s;
}
static char *s_strcpy(char *d, const char *s) {
  if (__builtin_expect(s && s[0] == '/', 0)) {
    char short_p[128];
    const char *eff = ohos_shorten_sandbox_path(s, short_p, sizeof short_p);
    return strcpy(d, eff);
  }
  return strcpy(d, s);
}
static char *s_strcpy_chk(char *d, const char *s, size_t dl) {
  (void)dl;
  return s_strcpy(d, s);
}
static char *s_strncpy_chk(char *d, const char *s, size_t n, size_t dl) {
  (void)dl;
  return strncpy(d, s, n);
}
static char *s_strcat_chk(char *d, const char *s, size_t dl) {
  (void)dl;
  return strcat(d, s);
}
static char *s_strncat_chk(char *d, const char *s, size_t n, size_t dl) {
  (void)dl;
  return strncat(d, s, n);
}
static char *s_strrchr_chk(const char *s, int c, size_t sl) {
  (void)sl;
  return s ? strrchr(s, c) : NULL;
}
static char *s_strchr_chk(const char *s, int c, size_t sl) {
  (void)sl;
  return s ? strchr(s, c) : NULL;
}
static void *s_memchr_chk(const void *s, int c, size_t n, size_t sl) {
  (void)sl;
  return s ? memchr(s, c, n) : NULL;
}
static char *s_stpcpy_chk(char *d, const char *s, size_t dl) {
  (void)dl;
  return stpcpy(d, s);
}
static char *s_stpncpy_chk(char *d, const char *s, size_t n, size_t dl) {
  (void)dl;
  return stpncpy(d, s, n);
}
static size_t s_strlcpy_chk(char *d, const char *s, size_t n, size_t dl) {
  (void)dl;
  return strlcpy(d, s, n);
}
static size_t s_strlcat_chk(char *d, const char *s, size_t n, size_t dl) {
  (void)dl;
  return strlcat(d, s, n);
}
static size_t s_fread_chk(void *ptr, size_t sz, size_t nm, FILE *fp, size_t buflen) {
  (void)buflen;
  return fread(ptr, sz, nm, fp);
}
static size_t s_fwrite_chk(const void *ptr, size_t sz, size_t nm, FILE *fp, size_t buflen) {
  (void)buflen;
  return fwrite(ptr, sz, nm, fp);
}
static char *s_fgets_chk(char *s, int size, FILE *fp, size_t buflen) {
  (void)buflen;
  return fgets(s, size, fp);
}
static ssize_t s_read_chk(int fd, void *buf, size_t n, size_t buflen) {
  (void)buflen;
  return ohos_events_read(fd, buf, n);
}
static ssize_t s_write_chk(int fd, const void *buf, size_t n, size_t buflen) {
  (void)buflen;
  return ohos_events_write(fd, buf, n);
}
static ssize_t s_pread_chk(int fd, void *buf, size_t n, off_t off, size_t buflen) {
  (void)buflen;
  ssize_t r = pread(fd, buf, n, off);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static ssize_t s_pwrite_chk(int fd, const void *buf, size_t n, off_t off, size_t buflen) {
  (void)buflen;
  ssize_t r = pwrite(fd, buf, n, off);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static char *s_strchrnul(const char *s, int c) {
  if (!s) return NULL;
  const char *p = strchr(s, c);
  return (char *)(p ? p : s + strlen(s));
}
static void *s_memrchr(const void *s, int c, size_t n) {
  const unsigned char *p = (const unsigned char *)s;
  unsigned char uc = (unsigned char)c;
  for (size_t i = n; i-- > 0;) {
    if (p[i] == uc) return (void *)(p + i);
  }
  return NULL;
}
static void *s_rawmemchr(const void *s, int c) {
  const unsigned char *p = (const unsigned char *)s;
  unsigned char uc = (unsigned char)c;
  while (*p != uc) p++;
  return (void *)p;
}
static int s_utimes(const char *p, const LinuxTimeval times[2]) {
  char mapped[1024];
  ohos_map_path(p, mapped, sizeof mapped);
  struct timeval tv[2];
  if (times) {
    tv[0].tv_sec = times[0].tv_sec; tv[0].tv_usec = (suseconds_t)times[0].tv_usec;
    tv[1].tv_sec = times[1].tv_sec; tv[1].tv_usec = (suseconds_t)times[1].tv_usec;
  }
  int r = utimes(mapped, times ? tv : NULL);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static pid_t s_waitpid(pid_t pid, int *status, int options) {
  pid_t r = waitpid(pid, status, options);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static char *s_strsignal(int sig) {
  int dsig = linux_sig_to_darwin(sig);
  return strsignal(dsig > 0 ? dsig : sig);
}

static int s_pthread_spin_init(void *lock, int pshared) {
  (void)pshared;
  if (!lock) return 22;
  atomic_store_explicit((_Atomic(int) *)lock, 0, memory_order_relaxed);
  return 0;
}
static int s_pthread_spin_destroy(void *lock) {
  if (!lock) return 22;
  atomic_store_explicit((_Atomic(int) *)lock, 0, memory_order_relaxed);
  return 0;
}
static int s_pthread_spin_trylock(void *lock) {
  if (!lock) return 22;
  int expected = 0;
  return atomic_compare_exchange_strong_explicit(
             (_Atomic(int) *)lock, &expected, 1, memory_order_acquire, memory_order_relaxed)
             ? 0
             : 16; /* EBUSY */
}
static int s_pthread_spin_lock(void *lock) {
  if (!lock) return 22;
  for (;;) {
    int expected = 0;
    if (atomic_compare_exchange_weak_explicit(
            (_Atomic(int) *)lock, &expected, 1, memory_order_acquire, memory_order_relaxed)) {
      return 0;
    }
    sched_yield();
  }
}
static int s_pthread_spin_unlock(void *lock) {
  if (!lock) return 22;
  atomic_store_explicit((_Atomic(int) *)lock, 0, memory_order_release);
  return 0;
}

static pid_t s_wait(int *status) {
  pid_t r = wait(status);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static pid_t s_wait4(pid_t pid, int *status, int options, void *rusage) {
  if (rusage) memset(rusage, 0, 144);
  pid_t r = waitpid(pid, status, options);
  if (r < 0) ohos_set_errno(errno);
  return r;
}
static int s_libc_start_main_stub(int (*main_fn)(int, char **, char **), int argc, char **argv) {
  (void)main_fn; (void)argc; (void)argv;
  return 0;
}
static int s_waitid(int idtype, unsigned id, void *infop, int options) {
  if (infop) memset(infop, 0, 128);
  int st = 0;
  pid_t r = waitpid(idtype == 1 ? (pid_t)id : -1, &st, options);
  if (r < 0) { ohos_set_errno(errno); return -1; }
  return 0;
}
static int s_open_chk(const char *path, int flags, mode_t mode) {
  return s_open(path, flags, (int)mode);
}
static int s_open_2(const char *path, int flags) {
  return s_open(path, flags, 0644);
}
static int s_openat_chk(int dirfd, const char *path, int flags, mode_t mode) {
  return s_openat(dirfd, path, flags, (int)mode);
}
static int s_openat_2(int dirfd, const char *path, int flags) {
  return s_openat(dirfd, path, flags, 0644);
}
static char *s_getcwd_chk(char *buf, size_t sz, size_t buflen) {
  (void)buflen;
  return getcwd(buf, sz);
}
static ssize_t s_readlink_chk(const char *path, char *buf, size_t sz, size_t buflen) {
  (void)buflen;
  return s_readlink(path, buf, sz);
}
static int s_vsnprintf_chk(char *dst, size_t sz, int flag, size_t slen, const char *fmt, OhosVaList *v) {
  (void)flag; (void)slen;
  return s_vsnprintf(dst, sz, fmt, v);
}
static int s_vsprintf_chk(char *dst, int flag, size_t slen, const char *fmt, OhosVaList *v) {
  (void)flag; (void)slen;
  return s_vsprintf(dst, fmt, v);
}
static int s_shmget(int key, size_t sz, int flg) {
  (void)key; (void)sz; (void)flg;
  ohos_set_errno(ENOSYS);
  return -1;
}
static void *s_shmat(int id, const void *addr, int flg) {
  (void)id; (void)addr; (void)flg;
  ohos_set_errno(ENOSYS);
  return (void *)-1;
}
static int s_shmdt(const void *addr) {
  (void)addr;
  ohos_set_errno(ENOSYS);
  return -1;
}
static int s_shmctl(int id, int cmd, void *buf) {
  (void)id; (void)cmd; (void)buf;
  ohos_set_errno(ENOSYS);
  return -1;
}
static int s_tcgetattr(int fd, void *t) {
  (void)fd;
  if (t) memset(t, 0, 60);
  ohos_set_errno(ENOTTY);
  return -1;
}
static int s_tcsetattr(int fd, int act, const void *t) {
  (void)fd; (void)act; (void)t;
  ohos_set_errno(ENOTTY);
  return -1;
}

/* dladdr & dl_iterate_phdr（C++ 异常栈展开与符号反查必需） */
typedef struct {
  const char *dli_fname;
  void *dli_fbase;
  const char *dli_sname;
  void *dli_saddr;
} LinuxDlInfo;

static int s_dladdr(const void *addr, LinuxDlInfo *info) {
  if (!info) return 0;
  OhosElfModule *m = ohos_elf_module_for_addr(addr);
  if (!m) {
    /* 严禁将宿主机 macOS Mach-O (.dylib / 可执行文件) 路径暴露给 OHOS ELF 侧，
     * 否则 libflutter.so / libunwind 的栈符号化器会 open+mmap 该文件并按 ELF64 e_shoff 解析引发无限 SIGSEGV 死循环 */
    memset(info, 0, sizeof *info);
    return 0;
  }
  info->dli_fname = m->path ? m->path : m->name;
  info->dli_fbase = (void *)m->base;
  info->dli_sname = NULL;
  info->dli_saddr = NULL;
  return 1;
}

typedef struct {
  uint64_t dlpi_addr;
  const char *dlpi_name;
  const void *dlpi_phdr;
  uint16_t dlpi_phnum;
} LinuxPhdrInfo;

static pthread_once_t g_dl_iter_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_dl_iter_mu;
static void init_dl_iter_mutex(void) {
  pthread_mutexattr_t attr;
  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(&g_dl_iter_mu, &attr);
  pthread_mutexattr_destroy(&attr);
}

static int s_dl_iterate_phdr(int (*cb)(LinuxPhdrInfo *, size_t, void *), void *data) {
  if (!cb) return 0;
  /* glibc/musl 规范要求 dl_iterate_phdr 串行化并发回调：小红书 libares.so 内嵌 libunwind
   * 在回调内无锁操作全局 EHHeaderParser LRU 链表，缺锁并发撕裂会触发数十万次 SIGSEGV 死循环。 */
  pthread_once(&g_dl_iter_once, init_dl_iter_mutex);
  pthread_mutex_lock(&g_dl_iter_mu);
  int r = 0;
  for (OhosElfModule *m = ohos_elf_modules_head(); m; m = m->next) {
    if (!m->phdr_copy || m->phnum <= 0) continue;
    LinuxPhdrInfo info = {m->base, m->name, m->phdr_copy, (uint16_t)m->phnum};
    r = cb(&info, sizeof info, data);
    if (r) break;
  }
  pthread_mutex_unlock(&g_dl_iter_mu);
  return r;
}

static void *s_dlvsym(void *h, const char *s, const char *v) { (void)v; return ohos_elf_dlsym(h, s); }

/* --------------------------------------------------------------------------
 * 7. 符号分发总表（Shim 优先 -> 宿主 ABI 兼容函数白名单直通）
 * -------------------------------------------------------------------------- */
typedef struct {
  const char *name;
  void *addr;
} MuslEntry;

/* 已审查与 ARM64 Linux/musl ABI 一致的 macOS libSystem / libz 函数白名单 */
static int is_host_abi_compatible(const char *n) {
  static const char *const ok[] = {
      /* 内存与字符串 */
      "malloc", "calloc", "realloc", "free", "posix_memalign", "aligned_alloc",
      "memcpy", "memmove", "memset", "memcmp", "memchr", "memmem", "bcmp", "bzero", "bcopy",
      "strlen", "strnlen", "strcpy", "strncpy", "strlcpy", "strcat", "strncat", "strlcat",
      "strcmp", "strncmp", "strcasecmp", "strncasecmp", "strchr", "strrchr", "strstr",
      "strpbrk", "strspn", "strcspn", "strtok", "strtok_r", "strdup", "strndup", "stpcpy",
      "strtol", "strtoll", "strtoul", "strtoull", "strtoimax", "strtoumax", "strtod", "strtof", "atoi", "atol", "atoll", "atof",
      "wcslen", "wmemchr", "wmemcmp", "wmemcpy", "wmemmove", "wmemset", "wcscmp", "wcsncmp",
      "wcstol", "wcstoll", "wcstoul", "wcstoull", "wcstod", "wcstof",
      "btowc", "wctob", "mbtowc", "mblen", "mbstowcs", "wcstombs",
      "mbrlen", "mbrtowc", "mbsrtowcs", "mbsnrtowcs", "wcrtomb", "wcsrtombs", "wcsnrtombs",
      /* 字符分类 */
      "isalnum", "isalpha", "isblank", "iscntrl", "isdigit", "isgraph", "islower",
      "isprint", "ispunct", "isspace", "isupper", "isxdigit", "tolower", "toupper",
      "iswalnum", "iswalpha", "iswblank", "iswcntrl", "iswdigit", "iswgraph", "iswlower",
      "iswprint", "iswpunct", "iswspace", "iswupper", "iswxdigit", "towlower", "towupper",
      /* 排序与工具 */
      "qsort", "bsearch", "abs", "labs", "llabs", "div", "ldiv", "lldiv", "rand", "srand",
      "getenv", "setenv", "unsetenv", "putenv",
      "localeconv", "catopen", "catgets", "catclose",
      /* stdio 非变参 */
      "fread", "fwrite", "fflush", "fgetc", "getc", "fputc", "putc", "fputs", "puts", "putchar",
      "fgets", "ungetc", "fseek", "fseeko", "ftell", "ftello", "rewind", "feof", "ferror", "clearerr",
      "fileno", "setvbuf", "setbuf", "fdopen", "tmpfile", "perror",
      /* 基础 POSIX / 时间 / 进程（路径和会返回 EAGAIN 的 I/O 均走上方 shim 包装，不直通！） */
      "mlock", "munlock", "mincore", "mkstemp", "pclose", "flock", "chown",
      "alarm", "pause", "umask", "fmemopen", "rand_r", "strcasestr", "nan", "nanf", "wctomb",
      "clock", "random", "srandom", "arc4random", "arc4random_buf", "arc4random_uniform",
      "srand48", "lrand48", "drand48", "erand48", "nrand48", "mrand48", "jrand48", "seed48", "lcong48",
      "dirname", "basename", "fchdir", "getcwd",
      "fdopendir", "closedir", "rewinddir", "dirfd",
      "getpid", "getppid", "getuid", "geteuid", "getgid", "getegid", "getpagesize", "isatty", "pathconf",
      "sleep", "usleep", "nanosleep", "time", "difftime", "mktime", "timegm", "strptime", "gmtime", "gmtime_r",
      "localtime", "localtime_r", "ctime", "ctime_r", "asctime", "asctime_r", "strftime", "sched_yield", "pthread_self", "pthread_equal", "pthread_exit",
      /* libm */
      "sin", "cos", "tan", "asin", "acos", "atan", "atan2", "sinh", "cosh", "tanh", "erf", "erfc", "erff", "erfcf", "scalbn", "scalbnf",
      "wcschr", "wcsrchr", "wcsftime", "ungetwc", "gethostname", "fchown", "setsid",
      "sinf", "cosf", "tanf", "asinf", "acosf", "atanf", "atan2f", "sinhf", "coshf", "tanhf",
      "exp", "exp2", "expm1", "log", "log2", "log10", "log1p", "pow", "sqrt", "cbrt", "hypot",
      "expf", "exp2f", "expm1f", "logf", "log2f", "log10f", "log1pf", "powf", "sqrtf", "cbrtf", "hypotf",
      "ceil", "floor", "trunc", "round", "lround", "llround", "rint", "nearbyint", "fmod", "remainder", "fma",
      "ceilf", "floorf", "truncf", "roundf", "lroundf", "llroundf", "rintf", "nearbyintf", "fmodf", "remainderf", "fmaf",
      "fabs", "fabsf", "copysign", "copysignf", "ldexp", "ldexpf", "frexp", "frexpf", "modf", "modff",
      "nextafter", "nextafterf", "asinh", "acosh", "atanh", "asinhf", "acoshf", "atanhf",
      /* libz (zlib 1.2/1.3 ABI 一致) */
      "adler32", "adler32_combine", "crc32", "crc32_combine", "compress", "compress2", "compressBound", "uncompress",
      "deflateInit_", "deflateInit2_", "deflate", "deflateEnd", "deflateReset", "deflateBound", "deflateParams",
      "deflateSetHeader", "deflateCopy",
      "inflateInit_", "inflateInit2_", "inflate", "inflateEnd", "inflateReset", "inflateReset2",
      "inflateGetHeader", "inflatePrime", "inflateCopy",
      "gzopen", "gzread", "gzwrite", "gzclose", "gzseek", "gztell", "gzeof", "gzerror", "gzflush", "gzsetparams",
      "zlibVersion", "zlibCompileFlags", "zError",
      NULL,
  };
  for (int i = 0; ok[i]; i++) {
    if (!strcmp(n, ok[i])) return 1;
  }
  return 0;
}

/* musl/Linux ARM64 glob_t <-> Darwin glob_t 跨 ABI 精确翻译（覆盖微信 libTPFFmpeg.so 等） */
typedef struct {
  size_t gl_pathc;
  char **gl_pathv;
  size_t gl_offs;
  int __dummy1;
  void *__dummy2[5];
} MuslGlob;

static int s_glob(const char *pattern, int flags, int (*errfunc)(const char *, int), MuslGlob *pglob) {
  if (!pattern || !pglob) return 1; /* GLOB_NOSPACE / invalid */
  char mapped[PATH_MAX];
  ohos_map_path(pattern, mapped, sizeof mapped);
  const char *p = mapped;

  /* musl GLOB_* -> Darwin GLOB_* 精确按位翻译 */
  int dflags = 0;
  if (flags & 0x0001) dflags |= GLOB_ERR;
  if (flags & 0x0002) dflags |= GLOB_MARK;
  if (flags & 0x0004) dflags |= GLOB_NOSORT;
  if (flags & 0x0010) dflags |= GLOB_NOCHECK;
  if (flags & 0x0040) dflags |= GLOB_NOESCAPE;
  if (flags & 0x1000) dflags |= GLOB_TILDE;

  int append = (flags & 0x0020) != 0;
  int dooffs = (flags & 0x0008) != 0;
  size_t offs = dooffs ? pglob->gl_offs : 0;
  if (!append) pglob->gl_offs = offs;
  size_t old_count = (append && pglob->gl_pathv) ? pglob->gl_pathc : 0;
  char **old_pathv = (append && pglob->gl_pathv) ? pglob->gl_pathv : NULL;

  glob_t dg;
  memset(&dg, 0, sizeof dg);
  int rc = glob(p, dflags, errfunc, &dg);
  if (rc != 0) {
    globfree(&dg);
    if (!append) {
      pglob->gl_pathc = 0;
      pglob->gl_pathv = NULL;
    }
    if (rc == GLOB_NOSPACE) return 1;
    if (rc == GLOB_ABORTED) return 2;
    if (rc == GLOB_NOMATCH) return 3;
    return rc;
  }

  size_t new_count = old_count + (size_t)dg.gl_pathc;
  size_t total_slots = offs + new_count + 1;
  char **out_v = (char **)calloc(total_slots, sizeof(char *));
  if (!out_v) {
    globfree(&dg);
    return 1;
  }
  if (old_pathv) {
    for (size_t i = 0; i < offs + old_count; i++) {
      out_v[i] = old_pathv[i];
    }
  }
  for (size_t i = 0; i < (size_t)dg.gl_pathc; i++) {
    out_v[offs + old_count + i] = dg.gl_pathv[i] ? strdup(dg.gl_pathv[i]) : NULL;
  }
  out_v[offs + new_count] = NULL;
  free(old_pathv);
  globfree(&dg);

  pglob->gl_pathc = new_count;
  pglob->gl_pathv = out_v;
  return 0;
}

static void s_globfree(MuslGlob *pglob) {
  if (!pglob || !pglob->gl_pathv) return;
  size_t total = pglob->gl_offs + pglob->gl_pathc;
  for (size_t i = 0; i < total; i++) {
    free(pglob->gl_pathv[i]);
  }
  free(pglob->gl_pathv);
  pglob->gl_pathv = NULL;
  pglob->gl_pathc = 0;
}

void *ohos_musl_lookup(const char *name) {
  if (!name) return NULL;
  if (!g_exported_stack_guard) g_exported_stack_guard = ohos_elf_stack_guard();
  g_exported_stdin = stdin;
  g_exported_stdout = stdout;
  g_exported_stderr = stderr;

  /* 进程全局数据对象（environ 必须返回实时 _NSGetEnviron() 的 char*** 地址！） */
  if (!strcmp(name, "environ") || !strcmp(name, "__environ")) return (void *)_NSGetEnviron();
  if (!strcmp(name, "optarg")) return &optarg;
  if (!strcmp(name, "optind")) return &optind;
  if (!strcmp(name, "opterr")) return &opterr;
  if (!strcmp(name, "optopt")) return &optopt;
  if (!strcmp(name, "tzname")) return g_exported_tzname;
  if (!strcmp(name, "timezone")) return &g_exported_timezone;
  if (!strcmp(name, "daylight")) return &g_exported_daylight;
  if (!strcmp(name, "__progname") || !strcmp(name, "program_invocation_name") ||
      !strcmp(name, "program_invocation_short_name")) {
    return &g_exported_progname;
  }
  if (!strcmp(name, "__dso_handle")) return &g_exported_dso_handle;

  void *ev = ohos_events_lookup(name);
  if (ev) return ev;
  void *net = ohos_net_lookup(name);
  if (net) return net;

  static const MuslEntry tbl[] = {
      /* musl 核心符号 */
      {"__errno_location", (void *)ohos_errno_location},
      {"__errno", (void *)ohos_errno_location},
      {"__stack_chk_guard", &g_exported_stack_guard},
      {"__stack_chk_fail", (void *)s_stack_chk_fail},
      {"__assert_fail", (void *)s_assert_fail},
      {"set_fatal_message", (void *)s_set_fatal_message},
      {"__at_fini", (void *)s_at_fini},
      {"__register_frame_info", (void *)s_register_frame_info},
      {"__deregister_frame_info", (void *)s_deregister_frame_info},
      {"__cxa_atexit", (void *)s_cxa_atexit},
      {"__cxa_finalize", (void *)s_cxa_finalize},
      {"__cxa_thread_atexit_impl", (void *)s_cxa_thread_atexit_impl},
      {"__ctype_get_mb_cur_max", (void *)s_ctype_get_mb_cur_max},
      {"__strlen_chk", (void *)s_strlen_chk},
      {"__fd_chk", (void *)s_fd_chk},
      {"__memcpy_chk", (void *)s_memcpy_chk},
      {"__memmove_chk", (void *)s_memmove_chk},
      {"__memset_chk", (void *)s_memset_chk},
      {"strcpy", (void *)s_strcpy},
      {"__strcpy_chk", (void *)s_strcpy_chk},
      {"__strncpy_chk", (void *)s_strncpy_chk},
      {"__strcat_chk", (void *)s_strcat_chk},
      {"__strncat_chk", (void *)s_strncat_chk},
      {"__strrchr_chk", (void *)s_strrchr_chk},
      {"__strchr_chk", (void *)s_strchr_chk},
      {"__memchr_chk", (void *)s_memchr_chk},
      {"__stpcpy_chk", (void *)s_stpcpy_chk},
      {"__stpncpy_chk", (void *)s_stpncpy_chk},
      {"__strlcpy_chk", (void *)s_strlcpy_chk},
      {"__strlcat_chk", (void *)s_strlcat_chk},
      {"__fread_chk", (void *)s_fread_chk},
      {"__fwrite_chk", (void *)s_fwrite_chk},
      {"__fgets_chk", (void *)s_fgets_chk},
      {"__read_chk", (void *)s_read_chk},
      {"__write_chk", (void *)s_write_chk},
      {"__pread_chk", (void *)s_pread_chk},
      {"__pwrite_chk", (void *)s_pwrite_chk},
      {"strchrnul", (void *)s_strchrnul},
      {"memrchr", (void *)s_memrchr},
      {"rawmemchr", (void *)s_rawmemchr},
      {"utimes", (void *)s_utimes},
      {"waitpid", (void *)s_waitpid},
      {"wait", (void *)s_wait},
      {"wait4", (void *)s_wait4},
      {"waitid", (void *)s_waitid},
      {"_Exit", (void *)_Exit},
      {"__libc_start_main", (void *)s_libc_start_main_stub},
      {"strsignal", (void *)s_strsignal},
      {"pthread_spin_init", (void *)s_pthread_spin_init},
      {"pthread_spin_destroy", (void *)s_pthread_spin_destroy},
      {"pthread_spin_lock", (void *)s_pthread_spin_lock},
      {"pthread_spin_trylock", (void *)s_pthread_spin_trylock},
      {"pthread_spin_unlock", (void *)s_pthread_spin_unlock},
      {"__open_chk", (void *)s_open_chk},
      {"__open_2", (void *)s_open_2},
      {"__openat_chk", (void *)s_openat_chk},
      {"__openat_2", (void *)s_openat_2},
      {"__getcwd_chk", (void *)s_getcwd_chk},
      {"__readlink_chk", (void *)s_readlink_chk},
      {"__vsnprintf_chk", (void *)s_vsnprintf_chk},
      {"__vsprintf_chk", (void *)s_vsprintf_chk},
      {"shmget", (void *)s_shmget},
      {"shmat", (void *)s_shmat},
      {"shmdt", (void *)s_shmdt},
      {"shmctl", (void *)s_shmctl},
      {"tcgetattr", (void *)s_tcgetattr},
      {"tcsetattr", (void *)s_tcsetattr},
      {"malloc_usable_size", (void *)s_malloc_usable_size},
      {"__musl_libc_globals", g_musl_libc_globals},
      {"fdsan_create_owner_tag", (void *)s_fdsan_create_owner_tag},
      {"fdsan_exchange_owner_tag", (void *)s_fdsan_exchange_owner_tag},
      {"fdsan_close_with_tag", (void *)s_fdsan_close_with_tag},
      {"fdsan_get_owner_tag", (void *)s_fdsan_get_owner_tag},
      {"fdsan_set_error_level", (void *)s_fdsan_set_error_level},
      {"fdsan_get_error_level", (void *)s_fdsan_get_error_level},
      {"pthread_gettid_np", (void *)s_pthread_gettid_np},
      {"_pthread_cleanup_push", (void *)s_pthread_cleanup_push},
      {"_pthread_cleanup_pop", (void *)s_pthread_cleanup_pop},
      {"dlns_init", (void *)s_dlns_init},
      {"dlns_create", (void *)s_dlns_create},
      {"dlns_create2", (void *)s_dlns_create},
      {"dlns_get", (void *)s_dlns_get},
      {"dlopen_ns", (void *)s_dlopen_ns},
      {"stdin", &g_exported_stdin},
      {"stdout", &g_exported_stdout},
      {"stderr", &g_exported_stderr},
      /* 变参跳板 */
      {"snprintf", (void *)ohos_snprintf_thunk},
      {"sprintf", (void *)ohos_sprintf_thunk},
      {"fprintf", (void *)ohos_fprintf_thunk},
      {"printf", (void *)ohos_printf_thunk},
      {"dprintf", (void *)ohos_dprintf_thunk},
      {"asprintf", (void *)ohos_asprintf_thunk},
      {"sscanf", (void *)ohos_sscanf_thunk},
      {"fscanf", (void *)ohos_fscanf_thunk},
      {"scanf", (void *)ohos_scanf_thunk},
      {"swprintf", (void *)ohos_swprintf_thunk},
      {"vsnprintf", (void *)s_vsnprintf},
      {"vsprintf", (void *)s_vsprintf},
      {"vfprintf", (void *)s_vfprintf},
      {"vprintf", (void *)s_vprintf},
      {"vdprintf", (void *)s_vdprintf},
      {"vasprintf", (void *)s_vasprintf},
      {"vsscanf", (void *)s_vsscanf},
      {"vfscanf", (void *)s_vfscanf},
      {"vscanf", (void *)s_vscanf},
      {"vswprintf", (void *)s_vswprintf},
      /* libboundscheck.so */
      {"memcpy_s", (void *)s_memcpy_s},
      {"memmove_s", (void *)s_memmove_s},
      {"memset_s", (void *)s_memset_s},
      {"strcpy_s", (void *)s_strcpy_s},
      {"strncpy_s", (void *)s_strncpy_s},
      {"strcat_s", (void *)s_strcat_s},
      {"strncat_s", (void *)s_strncat_s},
      {"snprintf_s", (void *)ohos_snprintf_s_thunk},
      {"sprintf_s", (void *)ohos_sprintf_s_thunk},
      {"vsnprintf_s", (void *)s_vsnprintf_s},
      {"vsprintf_s", (void *)s_vsprintf_s},
      /* pthread / 信号量 */
      {"pthread_mutexattr_init", (void *)s_mutexattr_init},
      {"pthread_mutexattr_destroy", (void *)s_mutexattr_destroy},
      {"pthread_mutexattr_settype", (void *)s_mutexattr_settype},
      {"pthread_mutexattr_gettype", (void *)s_mutexattr_gettype},
      {"pthread_mutexattr_setpshared", (void *)s_mutexattr_setpshared},
      {"pthread_mutexattr_setprotocol", (void *)s_mutexattr_setprotocol},
      {"pthread_mutex_init", (void *)s_mutex_init},
      {"pthread_mutex_destroy", (void *)s_mutex_destroy},
      {"pthread_mutex_lock", (void *)s_mutex_lock},
      {"pthread_mutex_trylock", (void *)s_mutex_trylock},
      {"pthread_mutex_unlock", (void *)s_mutex_unlock},
      {"pthread_mutex_timedlock", (void *)s_mutex_timedlock},
      {"pthread_condattr_init", (void *)s_condattr_init},
      {"pthread_condattr_destroy", (void *)s_condattr_destroy},
      {"pthread_condattr_setclock", (void *)s_condattr_setclock},
      {"pthread_condattr_getclock", (void *)s_condattr_getclock},
      {"pthread_cond_init", (void *)s_cond_init},
      {"pthread_cond_destroy", (void *)s_cond_destroy},
      {"pthread_cond_signal", (void *)s_cond_signal},
      {"pthread_cond_broadcast", (void *)s_cond_broadcast},
      {"pthread_cond_wait", (void *)s_cond_wait},
      {"pthread_cond_timedwait", (void *)s_cond_timedwait},
      {"pthread_cond_clockwait", (void *)s_cond_clockwait},
      {"pthread_atfork", (void *)s_pthread_atfork},
      {"__register_atfork", (void *)s_pthread_atfork},
      {"sched_setaffinity", (void *)s_sched_setaffinity},
      {"sched_getaffinity", (void *)s_sched_getaffinity},
      {"__sched_cpucount", (void *)s_sched_cpucount},
      {"sched_getcpu", (void *)s_sched_getcpu},
      {"nice", (void *)s_nice},
      {"memalign", (void *)s_memalign},
      {"fegetround", (void *)s_fegetround},
      {"fesetround", (void *)s_fesetround},
      {"sigemptyset", (void *)s_sigemptyset},
      {"sigfillset", (void *)s_sigfillset},
      {"sigaddset", (void *)s_sigaddset},
      {"sigdelset", (void *)s_sigdelset},
      {"sigismember", (void *)s_sigismember},
      {"sigaction", (void *)s_sigaction},
      {"add_special_signal_handler", (void *)s_add_special_signal_handler},
      {"add_special_handler_at_last", (void *)s_add_special_signal_handler},
      {"remove_special_signal_handler", (void *)s_remove_special_signal_handler},
      {"remove_all_special_handler", (void *)s_remove_all_special_handler},
      {"clear_special_signal_handler", (void *)s_remove_all_special_handler},
      {"setlinebuf", (void *)s_setlinebuf},
      {"signal", (void *)s_signal},
      {"bsd_signal", (void *)s_signal},
      {"sysv_signal", (void *)s_signal},
      {"pthread_sigmask", (void *)s_pthread_sigmask},
      {"sigprocmask", (void *)s_sigprocmask},
      {"raise", (void *)s_raise},
      {"kill", (void *)s_kill},
      {"abort", (void *)s_abort_tr},
      {"exit", (void *)s_exit_tr},
      {"_exit", (void *)s__exit_tr},
      {"pthread_kill", (void *)s_pthread_kill},
      {"pthread_getschedparam", (void *)s_pthread_getschedparam},
      {"pthread_setschedparam", (void *)s_pthread_setschedparam},
      {"setjmp", (void *)ohos_setjmp_asm},
      {"_setjmp", (void *)ohos_setjmp_asm},
      {"sigsetjmp", (void *)ohos_sigsetjmp_asm},
      {"__sigsetjmp", (void *)ohos_sigsetjmp_asm},
      {"longjmp", (void *)ohos_longjmp_asm},
      {"_longjmp", (void *)ohos_longjmp_asm},
      {"siglongjmp", (void *)s_siglongjmp},
      {"backtrace", (void *)s_backtrace},
      {"backtrace_symbols", (void *)s_backtrace_symbols},
      {"backtrace_symbols_fd", (void *)s_backtrace_symbols_fd},
      {"regcomp", (void *)s_regcomp},
      {"regexec", (void *)s_regexec},
      {"regfree", (void *)s_regfree},
      {"regerror", (void *)s_regerror},
      {"copy_file_range", (void *)s_copy_file_range},
      {"splice", (void *)s_splice},
      {"getrusage", (void *)s_getrusage},
      {"mremap", (void *)s_mremap},
      {"futimens", (void *)s_futimens},
      {"lseek", (void *)s_lseek},
      {"lseek64", (void *)s_lseek},
      {"readv", (void *)s_readv},
      {"preadv", (void *)s_preadv},
      {"preadv64", (void *)s_preadv},
      {"pwritev", (void *)s_pwritev},
      {"pwritev64", (void *)s_pwritev},
      {"futimes", (void *)s_futimes},
      {"times", (void *)s_times},
      {"seekdir", (void *)s_seekdir},
      {"telldir", (void *)s_telldir},
      {"getchar", (void *)s_getchar},
      {"getline", (void *)s_getline},
      {"ilogbf", (void *)s_ilogbf},
      {"logb", (void *)s_logb},
      {"logbf", (void *)s_logbf},
      {"sigsuspend", (void *)s_sigsuspend},
      {"strsep", (void *)s_strsep},
      {"get_crc_table", (void *)s_get_crc_table},
      {"writev", (void *)s_writev},
      {"pread", (void *)s_pread},
      {"pread64", (void *)s_pread},
      {"pwrite", (void *)s_pwrite},
      {"pwrite64", (void *)s_pwrite},
      {"fsync", (void *)s_fsync},
      {"fdatasync", (void *)s_fsync},
      {"ftruncate", (void *)s_ftruncate},
      {"ftruncate64", (void *)s_ftruncate},
      {"fallocate", (void *)s_fallocate},
      {"fallocate64", (void *)s_fallocate},
      {"posix_fallocate", (void *)s_posix_fallocate},
      {"posix_fallocate64", (void *)s_posix_fallocate},
      {"sysinfo", (void *)s_sysinfo},
      {"clock_nanosleep", (void *)s_clock_nanosleep},
      {"scandir", (void *)s_scandir},
      {"scandir64", (void *)s_scandir},
      {"alphasort", (void *)s_alphasort},
      {"alphasort64", (void *)s_alphasort},
      {"fnmatch", (void *)s_fnmatch},
      {"getrlimit", (void *)s_getrlimit},
      {"getrlimit64", (void *)s_getrlimit},
      {"setrlimit", (void *)s_setrlimit},
      {"setrlimit64", (void *)s_setrlimit},
      {"setpriority", (void *)s_setpriority},
      {"getpriority", (void *)s_getpriority},
      {"mallinfo", (void *)s_mallinfo},
      {"mallinfo2", (void *)s_mallinfo2},
      {"__libc_current_sigrtmin", (void *)s_sigrtmin},
      {"__libc_current_sigrtmax", (void *)s_sigrtmax},
      {"fchmod", (void *)s_fchmod},
      {"pipe", (void *)s_pipe},
      {"opendir", (void *)s_opendir},
      {"unlink", (void *)s_unlink},
      {"remove", (void *)s_remove},
      {"mkdir", (void *)s_mkdir},
      {"rmdir", (void *)s_rmdir},
      {"rename", (void *)s_rename},
      {"chmod", (void *)s_chmod},
      {"truncate", (void *)s_truncate},
      {"truncate64", (void *)s_truncate},
      {"realpath", (void *)s_realpath},
      {"chdir", (void *)s_chdir},
      {"link", (void *)s_link},
      {"symlink", (void *)s_symlink},
      {"utime", (void *)s_utime},
      {"fstatat64", (void *)s_fstatat},
      {"readdir64", (void *)s_readdir},
      {"readdir_r", (void *)s_readdir_r},
      {"readdir64_r", (void *)s_readdir_r},
      {"uncompress2", (void *)s_uncompress2},
      {"iconv_open", (void *)s_iconv_open},
      {"iconv", (void *)s_iconv},
      {"iconv_close", (void *)s_iconv_close},
      {"__gcov_dump", (void *)s_gcov_noop},
      {"__gcov_flush", (void *)s_gcov_noop},
      {"atexit", (void *)s_atexit},
      {"posix_fadvise", (void *)s_posix_fadvise},
      {"getpwuid", (void *)s_getpwuid},
      {"getpwuid_r", (void *)s_getpwuid_r},
      {"getpwnam", (void *)s_getpwnam},
      {"getpwnam_r", (void *)s_getpwnam_r},
      {"popen", (void *)s_popen},
      {"openlog", (void *)s_openlog},
      {"syslog", (void *)ohos_syslog_thunk},
      {"vsyslog", (void *)s_vsyslog},
      {"closelog", (void *)s_closelog},
      {"gzprintf", (void *)ohos_gzprintf_thunk},
      {"pthread_rwlock_init", (void *)s_rwlock_init},
      {"pthread_rwlock_destroy", (void *)s_rwlock_destroy},
      {"pthread_rwlock_rdlock", (void *)s_rwlock_rdlock},
      {"pthread_rwlock_wrlock", (void *)s_rwlock_wrlock},
      {"pthread_rwlock_tryrdlock", (void *)s_rwlock_tryrdlock},
      {"pthread_rwlock_trywrlock", (void *)s_rwlock_trywrlock},
      {"pthread_rwlock_unlock", (void *)s_rwlock_unlock},
      {"pthread_rwlockattr_init", (void *)s_rwlockattr_init},
      {"pthread_rwlockattr_destroy", (void *)s_rwlockattr_destroy},
      {"pthread_rwlockattr_setpshared", (void *)s_rwlockattr_setpshared},
      {"pthread_rwlockattr_getpshared", (void *)s_rwlockattr_getpshared},
      {"pthread_rwlockattr_setkind_np", (void *)s_rwlockattr_setkind_np},
      {"pthread_rwlockattr_getkind_np", (void *)s_rwlockattr_getkind_np},
      {"pthread_once", (void *)s_pthread_once},
      {"pthread_key_create", (void *)s_key_create},
      {"pthread_key_delete", (void *)s_key_delete},
      {"pthread_getspecific", (void *)s_getspecific},
      {"pthread_setspecific", (void *)s_setspecific},
      {"pthread_attr_init", (void *)s_attr_init},
      {"pthread_attr_destroy", (void *)s_attr_destroy},
      {"pthread_attr_setdetachstate", (void *)s_attr_setdetachstate},
      {"pthread_attr_getdetachstate", (void *)s_attr_getdetachstate},
      {"pthread_attr_setstacksize", (void *)s_attr_setstacksize},
      {"pthread_attr_getstacksize", (void *)s_attr_getstacksize},
      {"pthread_attr_setguardsize", (void *)s_attr_setguardsize},
      {"pthread_attr_getguardsize", (void *)s_attr_getguardsize},
      {"pthread_create", (void *)s_pthread_create},
      {"pthread_join", (void *)s_pthread_join},
      {"pthread_detach", (void *)s_pthread_detach},
      {"pthread_setname_np", (void *)s_pthread_setname},
      {"pthread_getname_np", (void *)s_pthread_getname},
      {"pthread_getattr_np", (void *)s_pthread_getattr_np},
      {"sem_init", (void *)s_sem_init},
      {"sem_destroy", (void *)s_sem_destroy},
      {"sem_post", (void *)s_sem_post},
      {"sem_wait", (void *)s_sem_wait},
      {"sem_timedwait", (void *)s_sem_timedwait},
      {"sem_trywait", (void *)s_sem_trywait},
      {"sem_getvalue", (void *)s_sem_getvalue},
      {"sched_get_priority_min", (void *)s_sched_get_priority_min},
      {"sched_get_priority_max", (void *)s_sched_get_priority_max},
      {"gettid", (void *)ohos_gettid},
      {"getproctid", (void *)ohos_gettid},
      {"getprocpid", (void *)getpid},
      /* 文件 / 系统调用 / 结构体翻译 */
      {"open", (void *)s_open},
      {"open64", (void *)s_open},
      {"creat", (void *)s_creat},
      {"creat64", (void *)s_creat},
      {"openat", (void *)s_openat},
      {"openat64", (void *)s_openat},
      {"fopen", (void *)s_fopen},
      {"freopen", (void *)s_freopen},
      {"fclose", (void *)s_fclose},
      {"fcntl", (void *)s_fcntl},
      {"ioctl", (void *)s_ioctl},
      {"stat", (void *)s_stat},
      {"stat64", (void *)s_stat},
      {"lstat", (void *)s_lstat},
      {"lstat64", (void *)s_lstat},
      {"fstat", (void *)s_fstat},
      {"fstat64", (void *)s_fstat},
      {"fstatat", (void *)s_fstatat},
      {"statvfs", (void *)s_statvfs},
      {"statfs", (void *)s_statfs},
      {"statfs64", (void *)s_statfs},
      {"fstatfs", (void *)s_fstatfs},
      {"fstatfs64", (void *)s_fstatfs},
      {"readdir", (void *)s_readdir},
      {"readlink", (void *)s_readlink},
      {"readlinkat", (void *)s_readlinkat},
      {"access", (void *)s_access},
      {"mbsinit", (void *)s_mbsinit},
      {"faccessat", (void *)s_faccessat},
      {"unlinkat", (void *)s_unlinkat},
      {"mkdirat", (void *)s_mkdirat},
      {"fchmodat", (void *)s_fchmodat},
      {"fchownat", (void *)s_fchownat},
      {"renameat", (void *)s_renameat},
      {"mknodat", (void *)s_mknodat},
      {"linkat", (void *)s_linkat},
      {"symlinkat", (void *)s_symlinkat},
      {"fork", (void *)s_fork},
      {"execve", (void *)s_execve},
      {"execvp", (void *)s_execvp},
      {"utimensat", (void *)s_utimensat},
      {"sendfile", (void *)s_sendfile},
      {"sysconf", (void *)s_sysconf},
      {"getpagesize", (void *)s_getpagesize},
      {"getauxval", (void *)s_getauxval},
      {"clock_gettime", (void *)s_clock_gettime},
      {"clock_getres", (void *)s_clock_getres},
      {"gettimeofday", (void *)s_gettimeofday},
      {"ftime", (void *)s_ftime},
      {"mmap", (void *)s_mmap},
      {"mmap64", (void *)s_mmap},
      {"munmap", (void *)s_munmap},
      {"mprotect", (void *)s_mprotect},
      {"madvise", (void *)s_madvise},
      {"msync", (void *)s_msync},
      {"pthread_getcpuclockid", (void *)s_pthread_getcpuclockid},
      {"getdtablesize", (void *)s_getdtablesize},
      {"res_init", (void *)s_res_init},
      {"__res_init", (void *)s_res_init},
      {"index", (void *)strchr},
      {"rindex", (void *)strrchr},
      {"mkstemps", (void *)s_mkstemps},
      {"mkdtemp", (void *)s_mkdtemp},
      {"memfd_create", (void *)s_memfd_create},
      {"sigaltstack", (void *)s_sigaltstack},
      {"sched_setscheduler", (void *)s_sched_noop},
      {"sched_getscheduler", (void *)s_sched_noop},
      {"sched_getparam", (void *)s_sched_noop},
      {"pthread_attr_getstack", (void *)s_pthread_attr_getstack},
      {"pthread_attr_setstack", (void *)s_pthread_attr_setstack},
      {"pthread_attr_setscope", (void *)s_sched_noop},
      {"pthread_attr_setschedpolicy", (void *)s_sched_noop},
      {"__fpclassifyf", (void *)s_fpclassifyf},
      {"inotify_init", (void *)s_inotify_init},
      {"inotify_init1", (void *)s_inotify_init1},
      {"inotify_add_watch", (void *)s_inotify_add_watch},
      {"inotify_rm_watch", (void *)s_inotify_rm_watch},
      {"tzset", (void *)s_tzset},
      {"getrandom", (void *)s_getrandom},
      {"getentropy", (void *)s_getentropy},
      {"process_vm_readv", (void *)s_process_vm_readv},
      {"process_vm_writev", (void *)s_process_vm_writev},
      {"uname", (void *)s_uname},
      {"syscall", (void *)s_syscall},
      {"prctl", (void *)s_prctl},
      /* locale 与字符串 / 数学 */
      {"setlocale", (void *)s_setlocale},
      {"newlocale", (void *)s_newlocale},
      {"freelocale", (void *)s_freelocale},
      {"uselocale", (void *)s_uselocale},
      {"isdigit_l", (void *)s_isdigit_l},
      {"islower_l", (void *)s_islower_l},
      {"isupper_l", (void *)s_isupper_l},
      {"isxdigit_l", (void *)s_isxdigit_l},
      {"tolower_l", (void *)s_tolower_l},
      {"toupper_l", (void *)s_toupper_l},
      {"iswalpha_l", (void *)s_iswalpha_l},
      {"iswblank_l", (void *)s_iswblank_l},
      {"iswcntrl_l", (void *)s_iswcntrl_l},
      {"iswdigit_l", (void *)s_iswdigit_l},
      {"iswlower_l", (void *)s_iswlower_l},
      {"iswprint_l", (void *)s_iswprint_l},
      {"iswpunct_l", (void *)s_iswpunct_l},
      {"iswspace_l", (void *)s_iswspace_l},
      {"iswupper_l", (void *)s_iswupper_l},
      {"iswxdigit_l", (void *)s_iswxdigit_l},
      {"towlower_l", (void *)s_towlower_l},
      {"towupper_l", (void *)s_towupper_l},
      {"strtod_l", (void *)s_strtod_l},
      {"strtof_l", (void *)s_strtof_l},
      {"strtold", (void *)s_strtold},
      {"strtold_l", (void *)s_strtold_l},
      {"wcstold", (void *)s_wcstold},
      {"lroundl", (void *)s_lroundl},
      {"llroundl", (void *)s_llroundl},
      {"roundl", (void *)s_roundl},
      {"floorl", (void *)s_floorl},
      {"ceill", (void *)s_ceill},
      {"truncl", (void *)s_truncl},
      {"frexpl", (void *)s_frexpl},
      {"ldexpl", (void *)s_ldexpl},
      {"sqrtl", (void *)s_sqrtl},
      {"strcoll_l", (void *)s_strcoll_l},
      {"strxfrm_l", (void *)s_strxfrm_l},
      {"strftime_l", (void *)s_strftime_l},
      {"wcscoll_l", (void *)s_wcscoll_l},
      {"wcsxfrm_l", (void *)s_wcsxfrm_l},
      {"strerror", (void *)s_strerror},
      {"strerror_r", (void *)s_strerror_r},
      {"sincos", (void *)s_sincos},
      {"sincosf", (void *)s_sincosf},
      {"glob", (void *)s_glob},
      {"globfree", (void *)s_globfree},
      /* 动态链接器 */
      {"dlopen", (void *)ohos_elf_dlopen},
      {"dlopen_impl", (void *)ohos_elf_dlopen_impl},
      {"dlsym", (void *)ohos_elf_dlsym},
      {"dlsym_impl", (void *)ohos_elf_dlsym_impl},
      {"dlvsym", (void *)s_dlvsym},
      {"dlclose", (void *)ohos_elf_dlclose},
      {"dlerror", (void *)ohos_elf_dlerror},
      {"dladdr", (void *)s_dladdr},
      {"dl_iterate_phdr", (void *)s_dl_iterate_phdr},
  };

  for (size_t i = 0; i < sizeof tbl / sizeof tbl[0]; i++) {
    if (!strcmp(tbl[i].name, name)) return tbl[i].addr;
  }

  if (is_host_abi_compatible(name)) {
    static const char *const host_libs[] = {
        "/usr/lib/libSystem.B.dylib",
        "/usr/lib/libz.1.dylib",
    };
    static _Atomic(void *) handles[2];
    for (int i = 0; i < 2; i++) {
      void *h = atomic_load(&handles[i]);
      if (!h) {
        h = dlopen(host_libs[i], RTLD_LAZY | RTLD_LOCAL);
        atomic_store(&handles[i], h);
      }
      if (h) {
        void *p = dlsym(h, name);
        if (p) return p;
      }
    }
  }
  return NULL;
}
