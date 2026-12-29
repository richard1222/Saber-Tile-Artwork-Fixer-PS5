/* Saber Tile Artwork Fixer - PS5 app tile PPSA99360 (ps5link title).
   Web UI on port 8731. Scans homebrew tile folders for wrong-size or
   missing sce_sys/icon0.png (want 512x512) and pic0.png/pic0.dds
   (want 16:9, 1920x1080-ish). Fix = back the original up beside it as
   <file>.bak-artfix, then write a generated correct-size placeholder
   bearing the title initial (v1: no PNG decode/re-encode of the
   original art; the backup keeps it recoverable).
   Retail-looking titles (CUSA*, PPSA0-6xxxx) are listed read-only and
   never touched; only PPSA7/8/9xxxx homebrew tiles are fixable.
   Single-threaded iterative server: no fork(), no pthread.
   opendir() is broken in ps5link titles; scan uses open()+getdents().
   Buffers are heap-allocated (FW 14.42 gives titles a tiny main stack).
   Only hand-declared ps5link catalog imports are used. */
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

extern void *malloc(size_t);
extern void *realloc(void *, size_t);
extern void free(void *);
extern void *memcpy(void *, const void *, size_t);
extern void *memset(void *, int, size_t);
extern int memcmp(const void *, const void *, size_t);
extern size_t strlen(const char *);
extern int strcmp(const char *, const char *);
extern int strncmp(const char *, const char *, size_t);
extern char *strchr(const char *, int);
extern char *strrchr(const char *, int);
extern int snprintf(char *, size_t, const char *, ...);
extern int vsnprintf(char *, size_t, const char *, va_list);
extern int sscanf(const char *, const char *, ...);
extern int atoi(const char *);
extern int open(const char *, int, ...);
extern int close(int);
extern long read(int, void *, size_t);
extern long write(int, const void *, size_t);
extern long lseek(int, long, int);
extern int getdents(int, char *, int);
extern int mkdir(const char *, unsigned int);
extern int rename(const char *, const char *);
extern int unlink(const char *);
extern int socket(int, int, int);
extern int bind(int, const void *, unsigned int);
extern int listen(int, int);
extern int accept(int, void *, unsigned int *);
extern long send(int, const void *, size_t, int);
extern long recv(int, void *, size_t, int);
extern int shutdown(int, int);
extern int sceKernelSendNotificationRequest(int, void *, size_t, int);

#define PORT 8731
#define MAX_TILES 1024
#define O_RDONLY 0
#define O_WRONLY 1
#define O_APPEND 0x0008
#define O_CREAT 0x0200
#define O_TRUNC 0x0400
#define O_DIRECTORY 0x00020000
#define SEEK_SET 0
#define SEEK_END 2
#define DT_DIR 4

static void notify(const char *fmt, ...) {
  static char req[3120];
  va_list ap;
  memset(req, 0, sizeof req);
  va_start(ap, fmt);
  vsnprintf(req + 45, 3075, fmt, ap);
  va_end(ap);
  sceKernelSendNotificationRequest(0, req, sizeof req, 0);
}

/* ---- growable string (heap) ---- */
typedef struct { char *buf; size_t len, cap; } sb_t;
static void sb_put(sb_t *s, const char *data, size_t n) {
  if (s->len + n + 1 > s->cap) {
    size_t cap = s->cap ? s->cap : 8192;
    while (s->len + n + 1 > cap) cap *= 2;
    s->buf = realloc(s->buf, cap);
    if (!s->buf) { s->len = s->cap = 0; return; }
    s->cap = cap;
  }
  memcpy(s->buf + s->len, data, n);
  s->len += n;
  s->buf[s->len] = 0;
}
static void sb_str(sb_t *s, const char *z) { sb_put(s, z, strlen(z)); }
static void sb_fmt(sb_t *s, const char *fmt, ...) {
  char tmp[1024];
  va_list ap; va_start(ap, fmt);
  vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  sb_str(s, tmp);
}
static void sb_html(sb_t *s, const char *z) {
  for (; *z; z++) {
    if (*z == '&') sb_str(s, "&amp;");
    else if (*z == '<') sb_str(s, "&lt;");
    else if (*z == '>') sb_str(s, "&gt;");
    else if (*z == '"') sb_str(s, "&quot;");
    else sb_put(s, z, 1);
  }
}

/* ---- small file helpers ---- */
static int file_size(const char *path, long long *out) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  long long sz = (long long)lseek(fd, 0, SEEK_END);
  close(fd);
  if (sz < 0) return -1;
  *out = sz;
  return 0;
}
static int read_head(const char *path, unsigned char *buf, int want) {
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  int got = 0;
  while (got < want) {
    long r = read(fd, buf + got, (size_t)(want - got));
    if (r <= 0) break;
    got += (int)r;
  }
  close(fd);
  return got;
}
static int write_all_fd(int fd, const void *buf, size_t n) {
  const char *p = (const char *)buf;
  while (n) {
    long w = write(fd, p, n);
    if (w <= 0) return -1;
    p += w; n -= (size_t)w;
  }
  return 0;
}
/* Copy src -> dst (dst must not exist as a backup we would clobber:
   caller checks). Verifies byte count. Returns 0 ok. */
static int copy_file(const char *src, const char *dst) {
  long long want = -1;
  if (file_size(src, &want) != 0) return -1;
  int in = open(src, O_RDONLY);
  if (in < 0) return -1;
  int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (out < 0) { close(in); return -1; }
  char *buf = malloc(65536);
  if (!buf) { close(in); close(out); return -1; }
  long long done = 0;
  int rc = 0;
  for (;;) {
    long r = read(in, buf, 65536);
    if (r < 0) { rc = -1; break; }
    if (r == 0) break;
    if (write_all_fd(out, buf, (size_t)r) != 0) { rc = -1; break; }
    done += r;
  }
  free(buf);
  close(in);
  if (close(out) != 0) rc = -1;
  if (done != want) rc = -1;
  long long back = -1;
  if (rc == 0 && (file_size(dst, &back) != 0 || back != want)) rc = -1;
  if (rc != 0) unlink(dst);
  return rc;
}
static void log_line(const char *fmt, ...) {
  char tmp[1024];
  va_list ap; va_start(ap, fmt);
  vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  int fd = open("/data/saber-artfix.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
  if (fd < 0) return; /* sandbox may deny /data; UI still reports */
  write_all_fd(fd, tmp, strlen(tmp));
  write_all_fd(fd, "\n", 1);
  close(fd);
}

/* ---- image dimension parsing ---- */
/* 0 ok, -1 missing/unreadable, -2 not a PNG */
static int png_dims(const char *path, int *w, int *h) {
  unsigned char b[32];
  int n = read_head(path, b, 32);
  if (n < 24) return -1;
  static const unsigned char sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
  if (memcmp(b, sig, 8) != 0) return -2;
  if (memcmp(b + 12, "IHDR", 4) != 0) return -2;
  *w = (b[16] << 24) | (b[17] << 16) | (b[18] << 8) | b[19];
  *h = (b[20] << 24) | (b[21] << 16) | (b[22] << 8) | b[23];
  return (*w > 0 && *h > 0) ? 0 : -2;
}
/* 0 ok, -1 missing/unreadable, -2 not a DDS */
static int dds_dims(const char *path, int *w, int *h) {
  unsigned char b[32];
  int n = read_head(path, b, 32);
  if (n < 20) return -1;
  if (memcmp(b, "DDS ", 4) != 0) return -2;
  *h = b[12] | (b[13] << 8) | (b[14] << 16) | (b[15] << 24);
  *w = b[16] | (b[17] << 8) | (b[18] << 16) | (b[19] << 24);
  return (*w > 0 && *h > 0) ? 0 : -2;
}
static int aspect_16x9(int w, int h) {
  if (w <= 0 || h <= 0) return 0;
  long long diff = (long long)w * 9 - (long long)h * 16;
  if (diff < 0) diff = -diff;
  return diff * 50 <= (long long)h * 16; /* within 2% */
}

/* ---- placeholder art: 1-bit palette PNG (stored DEFLATE) + raw DDS ---- */
static uint32_t crc_table[256];
static int crc_ready;
static uint32_t png_crc(const unsigned char *buf, size_t len) {
  if (!crc_ready) {
    for (uint32_t n = 0; n < 256; n++) {
      uint32_t c = n;
      for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      crc_table[n] = c;
    }
    crc_ready = 1;
  }
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; i++) c = crc_table[(c ^ buf[i]) & 0xFF] ^ (c >> 8);
  return c ^ 0xFFFFFFFFu;
}
/* 5x7 font, rows top->bottom, bit4 = leftmost. A-Z then 0-9. */
static const unsigned char font57[36][7] = {
  {14,17,17,31,17,17,17},{30,17,17,30,17,17,30},{14,17,16,16,16,17,14},
  {28,18,17,17,17,18,28},{31,16,16,30,16,16,31},{31,16,16,30,16,16,16},
  {14,17,16,23,17,17,15},{17,17,17,31,17,17,17},{14,4,4,4,4,4,14},
  {7,2,2,2,2,18,12},{17,18,20,24,20,18,17},{16,16,16,16,16,16,31},
  {17,27,21,21,17,17,17},{17,25,21,19,17,17,17},{14,17,17,17,17,17,14},
  {30,17,17,30,16,16,16},{14,17,17,17,21,18,13},{30,17,17,30,20,18,17},
  {15,16,16,14,1,1,30},{31,4,4,4,4,4,4},{17,17,17,17,17,17,14},
  {17,17,17,17,17,10,4},{17,17,17,21,21,21,10},{17,10,4,4,4,10,17},
  {17,10,4,4,4,4,4},{31,1,2,4,8,16,31},
  {14,17,19,21,25,17,14},{4,12,4,4,4,4,14},{14,17,1,6,8,16,31},
  {31,2,4,2,1,17,14},{2,6,10,18,31,2,2},{31,16,30,1,1,17,14},
  {6,8,16,30,17,17,14},{31,1,2,4,8,8,8},{14,17,17,14,17,17,14},
  {14,17,17,15,1,2,12}
};
static const unsigned char *glyph_for(char c) {
  if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
  if (c >= 'A' && c <= 'Z') return font57[c - 'A'];
  if (c >= '0' && c <= '9') return font57[26 + (c - '0')];
  return font57['S' - 'A'];
}
/* Pixel test for placeholder: border frame + big centered initial. */
static int placeholder_fg(int x, int y, int w, int h, char initial) {
  int inset = (w < h ? w : h) / 24;
  if (inset < 4) inset = 4;
  int thick = inset / 2;
  if (thick < 2) thick = 2;
  if (((x >= inset && x < inset + thick) || (x >= w - inset - thick && x < w - inset)) &&
      y >= inset && y < h - inset) return 1;
  if (((y >= inset && y < inset + thick) || (y >= h - inset - thick && y < h - inset)) &&
      x >= inset && x < w - inset) return 1;
  int gw = (w * 2) / 5, gh = (h * 3) / 5;
  if (gw > gh) gw = gh;
  gh = (gw * 7) / 5;
  int gx = (w - gw) / 2, gy = (h - gh) / 2;
  if (x >= gx && x < gx + gw && y >= gy && y < gy + gh) {
    int col = ((x - gx) * 5) / gw;
    int row = ((y - gy) * 7) / gh;
    const unsigned char *g = glyph_for(initial);
    if (g[row] & (1 << (4 - col))) return 1;
  }
  return 0;
}
static void put_be32(unsigned char *p, uint32_t v) {
  p[0] = (v >> 24) & 0xFF; p[1] = (v >> 16) & 0xFF;
  p[2] = (v >> 8) & 0xFF; p[3] = v & 0xFF;
}
static int png_chunk(int fd, const char *type, const unsigned char *data, uint32_t len) {
  unsigned char hdr[8];
  put_be32(hdr, len);
  memcpy(hdr + 4, type, 4);
  if (write_all_fd(fd, hdr, 8) != 0) return -1;
  if (len && write_all_fd(fd, data, len) != 0) return -1;
  /* CRC over type+data: compute in two passes without a big copy */
  uint32_t crc;
  {
    /* reuse png_crc on a small stack join when possible, else stream */
    if (len <= 4096) {
      unsigned char *tmp = malloc(len + 4);
      if (!tmp) return -1;
      memcpy(tmp, type, 4);
      if (len) memcpy(tmp + 4, data, len);
      crc = png_crc(tmp, len + 4);
      free(tmp);
    } else {
      /* manual streaming CRC */
      if (!crc_ready) { unsigned char z = 0; png_crc(&z, 0); }
      uint32_t c = 0xFFFFFFFFu;
      for (int i = 0; i < 4; i++)
        c = crc_table[(c ^ (unsigned char)type[i]) & 0xFF] ^ (c >> 8);
      for (uint32_t i = 0; i < len; i++)
        c = crc_table[(c ^ data[i]) & 0xFF] ^ (c >> 8);
      crc = c ^ 0xFFFFFFFFu;
    }
  }
  unsigned char cb[4];
  put_be32(cb, crc);
  return write_all_fd(fd, cb, 4);
}
/* Write 1-bit palette PNG placeholder to path (tmp+rename by caller). */
static int write_placeholder_png(const char *path, int w, int h, char initial) {
  int rowbytes = (w + 7) / 8;
  size_t raw_len = (size_t)(rowbytes + 1) * (size_t)h;
  unsigned char *raw = malloc(raw_len);
  if (!raw) return -1;
  for (int y = 0; y < h; y++) {
    unsigned char *row = raw + (size_t)y * (rowbytes + 1);
    row[0] = 0; /* filter none */
    memset(row + 1, 0, (size_t)rowbytes);
    for (int x = 0; x < w; x++)
      if (placeholder_fg(x, y, w, h, initial))
        row[1 + x / 8] |= (unsigned char)(0x80 >> (x % 8));
  }
  uint32_t adler_a = 1, adler_b = 0;
  for (size_t i = 0; i < raw_len; i++) {
    adler_a = (adler_a + raw[i]) % 65521;
    adler_b = (adler_b + adler_a) % 65521;
  }
  /* zlib stream: 0x78 0x01 + stored blocks (<=65535) + adler32 BE */
  size_t blocks = (raw_len + 65534) / 65535;
  size_t z_len = 2 + raw_len + blocks * 5 + 4;
  unsigned char *z = malloc(z_len);
  if (!z) { free(raw); return -1; }
  size_t zp = 0, off = 0;
  z[zp++] = 0x78; z[zp++] = 0x01;
  while (off < raw_len) {
    size_t chunk = raw_len - off;
    if (chunk > 65535) chunk = 65535;
    z[zp++] = (off + chunk >= raw_len) ? 1 : 0;
    z[zp++] = chunk & 0xFF; z[zp++] = (chunk >> 8) & 0xFF;
    uint32_t nlen = (~(uint32_t)chunk) & 0xFFFF;
    z[zp++] = nlen & 0xFF; z[zp++] = (nlen >> 8) & 0xFF;
    memcpy(z + zp, raw + off, chunk);
    zp += chunk; off += chunk;
  }
  put_be32(z + zp, (adler_b << 16) | adler_a);
  zp += 4;
  free(raw);

  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0) { free(z); return -1; }
  int rc = 0;
  static const unsigned char sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
  if (write_all_fd(fd, sig, 8) != 0) rc = -1;
  unsigned char ihdr[13];
  put_be32(ihdr, (uint32_t)w);
  put_be32(ihdr + 4, (uint32_t)h);
  ihdr[8] = 1;  /* bit depth 1 */
  ihdr[9] = 3;  /* palette */
  ihdr[10] = ihdr[11] = ihdr[12] = 0;
  static const unsigned char plte[6] = {16, 24, 32, 55, 213, 232};
  if (rc == 0 && png_chunk(fd, "IHDR", ihdr, 13) != 0) rc = -1;
  if (rc == 0 && png_chunk(fd, "PLTE", plte, 6) != 0) rc = -1;
  if (rc == 0 && png_chunk(fd, "IDAT", z, (uint32_t)zp) != 0) rc = -1;
  if (rc == 0 && png_chunk(fd, "IEND", NULL, 0) != 0) rc = -1;
  free(z);
  if (close(fd) != 0) rc = -1;
  if (rc != 0) unlink(path);
  return rc;
}
/* Uncompressed A8R8G8B8 DDS placeholder (for pic0.dds replacement). */
static int write_placeholder_dds(const char *path, int w, int h, char initial) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0) return -1;
  unsigned char hdr[128];
  memset(hdr, 0, sizeof hdr);
  memcpy(hdr, "DDS ", 4);
  #define LE32(off, v) do { uint32_t _v = (uint32_t)(v); \
    hdr[off] = _v & 0xFF; hdr[off+1] = (_v >> 8) & 0xFF; \
    hdr[off+2] = (_v >> 16) & 0xFF; hdr[off+3] = (_v >> 24) & 0xFF; } while (0)
  LE32(4, 124);
  LE32(8, 0x100F);            /* CAPS|HEIGHT|WIDTH|PITCH|PIXELFORMAT */
  LE32(12, h);
  LE32(16, w);
  LE32(20, w * 4);            /* pitch */
  LE32(76, 32);               /* pf size */
  LE32(80, 0x41);             /* RGB|ALPHAPIXELS */
  LE32(88, 32);               /* bit count */
  LE32(92, 0x00FF0000);       /* R mask */
  LE32(96, 0x0000FF00);       /* G mask */
  LE32(100, 0x000000FF);      /* B mask */
  LE32(104, 0xFF000000);      /* A mask */
  LE32(108, 0x1000);          /* DDSCAPS_TEXTURE */
  #undef LE32
  int rc = write_all_fd(fd, hdr, 128);
  unsigned char *row = malloc((size_t)w * 4);
  if (!row) rc = -1;
  for (int y = 0; rc == 0 && y < h; y++) {
    for (int x = 0; x < w; x++) {
      unsigned char *px = row + (size_t)x * 4; /* B,G,R,A */
      if (placeholder_fg(x, y, w, h, initial)) {
        px[0] = 232; px[1] = 213; px[2] = 55; px[3] = 255;
      } else {
        px[0] = 32; px[1] = 24; px[2] = 16; px[3] = 255;
      }
    }
    rc = write_all_fd(fd, row, (size_t)w * 4);
  }
  free(row);
  if (close(fd) != 0) rc = -1;
  if (rc != 0) unlink(path);
  return rc;
}

/* ---- tile scan ---- */
typedef struct {
  char path[512];
  char id[32];
  char name[128];
  int fixable;          /* PPSA7/8/9xxxx and not self */
  int icon_state;       /* 0 ok, 1 wrong size, 2 missing, 3 unreadable */
  int icon_w, icon_h;
  int pic_state;        /* 0 ok, 1 wrong aspect, 2 missing, 3 unreadable */
  int pic_w, pic_h;
  int pic_is_dds;
  char note[192];
} tile_t;
static tile_t *tiles;
static int ntiles;
static int scan_roots_ok, scan_roots_tried;
static char last_action[512] = "No fix run yet this session.";
static int sess_fixed, sess_skipped;

static int is_title_id(const char *s) {
  if (strlen(s) != 9) return 0;
  for (int i = 0; i < 4; i++) if (s[i] < 'A' || s[i] > 'Z') return 0;
  for (int i = 4; i < 9; i++) if (s[i] < '0' || s[i] > '9') return 0;
  return 1;
}
static void read_title_name(const char *dir, char *out, size_t cap) {
  out[0] = 0;
  char path[640];
  snprintf(path, sizeof path, "%s/sce_sys/param.json", dir);
  char *buf = malloc(16384);
  if (!buf) return;
  int n = read_head(path, (unsigned char *)buf, 16383);
  if (n <= 0) { free(buf); return; }
  buf[n] = 0;
  const char *p = buf;
  /* crude: first "titleName" value */
  while ((p = strchr(p, '"')) != NULL) {
    if (strncmp(p, "\"titleName\"", 11) == 0) {
      const char *colon = strchr(p + 11, ':');
      if (!colon) break;
      const char *q1 = strchr(colon, '"');
      if (!q1) break;
      const char *q2 = strchr(q1 + 1, '"');
      if (!q2) break;
      size_t len = (size_t)(q2 - q1 - 1);
      if (len >= cap) len = cap - 1;
      memcpy(out, q1 + 1, len);
      out[len] = 0;
      break;
    }
    p++;
  }
  free(buf);
}
static void examine_tile(const char *dir, const char *id) {
  if (ntiles >= MAX_TILES) return;
  char p[640];
  int w = 0, h = 0, rc;
  tile_t *t = &tiles[ntiles];
  memset(t, 0, sizeof *t);
  snprintf(t->path, sizeof t->path, "%s", dir);
  snprintf(t->id, sizeof t->id, "%s", id);
  read_title_name(dir, t->name, sizeof t->name);
  if (!t->name[0]) snprintf(t->name, sizeof t->name, "%s", id);
  t->fixable = (strncmp(id, "PPSA", 4) == 0 && id[4] >= '7' && id[4] <= '9' &&
                strcmp(id, "PPSA99360") != 0);
  snprintf(p, sizeof p, "%s/sce_sys/icon0.png", dir);
  rc = png_dims(p, &w, &h);
  if (rc == 0) {
    t->icon_w = w; t->icon_h = h;
    t->icon_state = (w == 512 && h == 512) ? 0 : 1;
  } else {
    long long sz;
    t->icon_state = (file_size(p, &sz) == 0) ? 3 : 2;
  }
  snprintf(p, sizeof p, "%s/sce_sys/pic0.png", dir);
  rc = png_dims(p, &w, &h);
  if (rc == 0) {
    t->pic_w = w; t->pic_h = h; t->pic_is_dds = 0;
    t->pic_state = aspect_16x9(w, h) ? 0 : 1;
  } else {
    long long sz;
    if (file_size(p, &sz) == 0) {
      t->pic_state = 3; t->pic_is_dds = 0;
    } else {
      snprintf(p, sizeof p, "%s/sce_sys/pic0.dds", dir);
      rc = dds_dims(p, &w, &h);
      if (rc == 0) {
        t->pic_w = w; t->pic_h = h; t->pic_is_dds = 1;
        t->pic_state = aspect_16x9(w, h) ? 0 : 1;
      } else if (file_size(p, &sz) == 0) {
        t->pic_state = 3; t->pic_is_dds = 1;
      } else {
        t->pic_state = 2;
      }
    }
  }
  ntiles++;
}
static void scan_root(const char *root) {
  scan_roots_tried++;
  int fd = open(root, O_RDONLY | O_DIRECTORY);
  if (fd < 0) return;
  scan_roots_ok++;
  char *buf = malloc(32768);
  if (!buf) { close(fd); return; }
  int n;
  while ((n = getdents(fd, buf, 32768)) > 0) {
    int off = 0;
    while (off + 8 <= n) {
      unsigned char *e = (unsigned char *)buf + off;
      unsigned int reclen = e[4] | (e[5] << 8);
      unsigned int type = e[6];
      unsigned int namlen = e[7];
      if (reclen < 8 || off + (int)reclen > n) break;
      char name[256];
      if (namlen > 255) namlen = 255;
      memcpy(name, e + 8, namlen);
      name[namlen] = 0;
      off += (int)reclen;
      if (name[0] == '.' || name[0] == 0) continue;
      if (type != 0 && type != DT_DIR) continue;
      char dir[640], probe[768];
      if (snprintf(dir, sizeof dir, "%s/%s", root, name) >= (int)sizeof dir)
        continue;
      snprintf(probe, sizeof probe, "%s/sce_sys", dir);
      int pfd = open(probe, O_RDONLY | O_DIRECTORY);
      if (pfd >= 0) {
        close(pfd);
        examine_tile(dir, name);
      } else if (is_title_id(name)) {
        examine_tile(dir, name); /* title folder, art/sce_sys missing */
      }
      if (ntiles >= MAX_TILES) break;
    }
    if (ntiles >= MAX_TILES) break;
  }
  free(buf);
  close(fd);
}
static void rescan(void) {
  if (!tiles) tiles = malloc(sizeof(tile_t) * MAX_TILES);
  ntiles = 0;
  scan_roots_ok = scan_roots_tried = 0;
  if (!tiles) return;
  scan_root("/mnt/ext0");
  scan_root("/mnt/ext1/homebrew");
  scan_root("/data/homebrew");
  int bad = 0;
  for (int i = 0; i < ntiles; i++)
    if (tiles[i].icon_state != 0 || tiles[i].pic_state != 0) bad++;
  log_line("scan roots_ok=%d/%d tiles=%d needing_attention=%d",
           scan_roots_ok, scan_roots_tried, ntiles, bad);
}

/* ---- fix ---- */
static char initial_of(const tile_t *t) {
  for (const char *p = t->name; *p; p++) {
    if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
        (*p >= '0' && *p <= '9'))
      return *p;
  }
  return t->id[4] ? t->id[4] : 'S';
}
/* Replace one art file with placeholder. Returns 1 fixed, 0 skipped. */
static int fix_one_file(const char *path, int exists, int is_dds,
                        int w, int h, char initial, char *why, size_t why_cap) {
  char bak[768], tmp[768];
  snprintf(bak, sizeof bak, "%s.bak-artfix", path);
  snprintf(tmp, sizeof tmp, "%s.artfix-tmp", path);
  if (exists) {
    long long sz;
    if (file_size(bak, &sz) == 0) {
      snprintf(why, why_cap, "backup %s already exists, left alone", bak);
      return 0;
    }
    if (copy_file(path, bak) != 0) {
      snprintf(why, why_cap, "backup copy failed for %s, not touched", path);
      return 0;
    }
  }
  int rc = is_dds ? write_placeholder_dds(tmp, w, h, initial)
                  : write_placeholder_png(tmp, w, h, initial);
  if (rc != 0) {
    unlink(tmp);
    snprintf(why, why_cap, "placeholder write failed for %s", path);
    return 0;
  }
  if (rename(tmp, path) != 0) {
    if (exists) unlink(path);
    if (rename(tmp, path) != 0) {
      unlink(tmp);
      snprintf(why, why_cap, "rename into place failed for %s (backup kept)", path);
      return 0;
    }
  }
  int vw = 0, vh = 0;
  rc = is_dds ? dds_dims(path, &vw, &vh) : png_dims(path, &vw, &vh);
  if (rc != 0 || vw != w || vh != h) {
    snprintf(why, why_cap, "wrote %s but read-back dims %dx%d, backup kept",
             path, vw, vh);
    return 0;
  }
  snprintf(why, why_cap, "%s -> placeholder %dx%d%s", path, w, h,
           exists ? " (original in .bak-artfix)" : " (was missing)");
  return 1;
}
static void fix_tile(int idx) {
  if (idx < 0 || idx >= ntiles) return;
  tile_t *t = &tiles[idx];
  if (!t->fixable) {
    snprintf(t->note, sizeof t->note, "read-only (retail/self), not touched");
    sess_skipped++;
    log_line("skip %s %s retail/self", t->id, t->path);
    return;
  }
  char sce[640], p[768], why[512];
  snprintf(sce, sizeof sce, "%s/sce_sys", t->path);
  mkdir(sce, 0777); /* may already exist */
  char initial = initial_of(t);
  int fixed = 0, skipped = 0;
  sb_t notes = {0};
  if (t->icon_state != 0) {
    snprintf(p, sizeof p, "%s/icon0.png", sce);
    if (fix_one_file(p, t->icon_state != 2, 0, 512, 512, initial,
                     why, sizeof why)) fixed++; else skipped++;
    sb_str(&notes, why); sb_str(&notes, " ");
  }
  if (t->pic_state != 0) {
    if (t->pic_state == 2)
      snprintf(p, sizeof p, "%s/pic0.png", sce);
    else
      snprintf(p, sizeof p, "%s/pic0.%s", sce, t->pic_is_dds ? "dds" : "png");
    if (fix_one_file(p, t->pic_state != 2, t->pic_is_dds && t->pic_state != 2,
                     1920, 1080, initial, why, sizeof why)) fixed++;
    else skipped++;
    sb_str(&notes, why); sb_str(&notes, " ");
  }
  if (fixed == 0 && skipped == 0)
    sb_str(&notes, "art already correct, nothing to fix");
  snprintf(t->note, sizeof t->note, "%s", notes.buf ? notes.buf : "");
  free(notes.buf);
  sess_fixed += fixed;
  sess_skipped += skipped;
  log_line("fix %s %s fixed_files=%d skipped=%d %s",
           t->id, t->path, fixed, skipped, t->note);
  /* refresh this tile's states */
  int keep = ntiles;
  char dir[512], id[32], note[192];
  snprintf(dir, sizeof dir, "%s", t->path);
  snprintf(id, sizeof id, "%s", t->id);
  snprintf(note, sizeof note, "%s", t->note);
  ntiles = idx;
  examine_tile(dir, id);
  ntiles = keep;
  snprintf(tiles[idx].note, sizeof tiles[idx].note, "%s", note);
}

/* ---- HTTP ---- */
static int send_all(int fd, const void *buf, size_t n) {
  const char *p = (const char *)buf;
  while (n) {
    long w = send(fd, p, n, 0);
    if (w <= 0) return -1;
    p += w; n -= (size_t)w;
  }
  return 0;
}
static void send_body(int fd, const char *ctype, const char *body, size_t len) {
  char hdr[512];
  int n = snprintf(hdr, sizeof hdr,
    "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %lld\r\n"
    "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
    ctype, (long long)len);
  send_all(fd, hdr, (size_t)n);
  if (len) send_all(fd, body, len);
}
static const char *state_text(int state, int w, int h, char *buf, size_t cap) {
  if (state == 0) snprintf(buf, cap, "OK %dx%d", w, h);
  else if (state == 1) snprintf(buf, cap, "WRONG %dx%d", w, h);
  else if (state == 2) snprintf(buf, cap, "MISSING");
  else snprintf(buf, cap, "UNREADABLE");
  return buf;
}
static void render_page(int fd) {
  int bad = 0, fixable_bad = 0;
  for (int i = 0; i < ntiles; i++) {
    if (tiles[i].icon_state != 0 || tiles[i].pic_state != 0) {
      bad++;
      if (tiles[i].fixable) fixable_bad++;
    }
  }
  sb_t s = {0};
  sb_str(&s,
    "<!doctype html><html><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>Saber Tile Artwork Fixer</title><style>"
    "body{font-family:system-ui,sans-serif;background:#101820;color:#e8f4f8;margin:16px}"
    "a{color:#37d5e8}table{border-collapse:collapse;width:100%}"
    "td,th{border:1px solid #2a3a44;padding:6px;text-align:left;font-size:14px}"
    ".bad{color:#ffb347}.ok{color:#7be495}.ro{color:#8aa0ab}"
    "button{background:#37d5e8;border:0;padding:10px 16px;border-radius:6px;font-size:16px}"
    "</style></head><body><h1>Saber Tile Artwork Fixer</h1>");
  sb_fmt(&s,
    "<p>Scanned roots readable: %d/%d (/mnt/ext0, /mnt/ext1/homebrew, "
    "/data/homebrew). Tiles found: <b>%d</b>. Needing attention: <b>%d</b> "
    "(%d fixable homebrew). Session: %d file(s) fixed, %d skipped.</p>",
    scan_roots_ok, scan_roots_tried, ntiles, bad, fixable_bad,
    sess_fixed, sess_skipped);
  if (ntiles == 0)
    sb_str(&s, "<p class=bad>No tiles visible. The title sandbox may be "
               "blocking /mnt and /data on this firmware; nothing was "
               "changed. That empty result is the honest scan result.</p>");
  sb_str(&s, "<p>Last action: ");
  sb_html(&s, last_action);
  sb_str(&s,
    "</p><p>Fix backs the original up beside it as <code>.bak-artfix</code>, "
    "then writes a generated correct-size placeholder with the title "
    "initial (icon 512x512, pic 1920x1080). Retail titles are read-only. "
    "Log: /data/saber-artfix.log (if writable).</p>"
    "<p><a href=/rescan><button>Rescan</button></a> "
    "<a href=/fixall onclick=\"return confirm('Fix all fixable tiles? "
    "Originals are backed up as .bak-artfix first.')\">"
    "<button>Fix all fixable</button></a></p>"
    "<table><tr><th>Title</th><th>Path</th><th>icon0.png</th>"
    "<th>pic0</th><th>Action / note</th></tr>");
  for (int i = 0; i < ntiles; i++) {
    tile_t *t = &tiles[i];
    char ib[64], pb[64];
    int needs = (t->icon_state != 0 || t->pic_state != 0);
    sb_str(&s, "<tr><td>");
    sb_html(&s, t->name);
    sb_fmt(&s, "<br><small>%s%s</small></td><td><small>", t->id,
           t->fixable ? "" : " (read-only)");
    sb_html(&s, t->path);
    sb_fmt(&s, "</small></td><td class=%s>%s</td><td class=%s>%s%s</td><td>",
           t->icon_state == 0 ? "ok" : "bad",
           state_text(t->icon_state, t->icon_w, t->icon_h, ib, sizeof ib),
           t->pic_state == 0 ? "ok" : "bad",
           state_text(t->pic_state, t->pic_w, t->pic_h, pb, sizeof pb),
           t->pic_is_dds ? " dds" : "");
    if (needs && t->fixable)
      sb_fmt(&s, "<a href=/fix?i=%d onclick=\"return confirm('Fix this "
                 "tile? Original backed up first.')\">Fix</a> ", i);
    else if (needs)
      sb_str(&s, "<span class=ro>read-only</span> ");
    sb_html(&s, t->note);
    sb_str(&s, "</td></tr>");
  }
  sb_str(&s, "</table></body></html>");
  send_body(fd, "text/html; charset=utf-8", s.buf ? s.buf : "", s.len);
  free(s.buf);
}
static const char *find_ci(const char *hay, const char *needle) {
  size_t nl = strlen(needle);
  for (; *hay; hay++) {
    size_t i = 0;
    while (i < nl && hay[i]) {
      char a = hay[i], b = needle[i];
      if (a >= 'A' && a <= 'Z') a += 32;
      if (b >= 'A' && b <= 'Z') b += 32;
      if (a != b) break;
      i++;
    }
    if (i == nl) return hay;
  }
  return NULL;
}
static void handle_conn(int fd) {
  char *req = malloc(8192);
  if (!req) { close(fd); return; }
  size_t used = 0;
  while (used < 8191) {
    long r = recv(fd, req + used, 8191 - used, 0);
    if (r <= 0) break;
    used += (size_t)r;
    req[used] = 0;
    if (find_ci(req, "\r\n\r\n")) break;
  }
  req[used] = 0;
  char method[16] = {0}, target[1024] = {0};
  if (sscanf(req, "%15s %1023s", method, target) == 2 &&
      strcmp(method, "GET") == 0) {
    if (!strcmp(target, "/") || !strcmp(target, "/index.html")) {
      if (ntiles == 0) rescan();
      render_page(fd);
    } else if (!strcmp(target, "/rescan")) {
      rescan();
      snprintf(last_action, sizeof last_action,
               "Rescanned: %d tiles, roots readable %d/%d.",
               ntiles, scan_roots_ok, scan_roots_tried);
      render_page(fd);
    } else if (!strncmp(target, "/fix?i=", 7)) {
      int i = atoi(target + 7);
      if (i >= 0 && i < ntiles) {
        fix_tile(i);
        snprintf(last_action, sizeof last_action, "Fix %s: %s",
                 tiles[i].id, tiles[i].note);
      }
      render_page(fd);
    } else if (!strcmp(target, "/fixall")) {
      int before_f = sess_fixed, before_s = sess_skipped, count = 0;
      for (int i = 0; i < ntiles; i++) {
        if (tiles[i].fixable &&
            (tiles[i].icon_state != 0 || tiles[i].pic_state != 0)) {
          fix_tile(i);
          count++;
        }
      }
      snprintf(last_action, sizeof last_action,
               "Fix-all: %d tile(s), %d file(s) fixed, %d skipped. "
               "Originals kept as .bak-artfix.",
               count, sess_fixed - before_f, sess_skipped - before_s);
      log_line("fixall tiles=%d fixed=%d skipped=%d",
               count, sess_fixed - before_f, sess_skipped - before_s);
      render_page(fd);
    } else {
      const char *b = "not found\n";
      send_body(fd, "text/plain", b, strlen(b));
    }
  } else {
    const char *b = "not found\n";
    send_body(fd, "text/plain", b, strlen(b));
  }
  free(req);
  shutdown(fd, 2);
  close(fd);
}

int main(void) {
  int s = socket(2 /* AF_INET */, 1 /* SOCK_STREAM */, 0);
  if (s < 0) { notify("Saber Artwork Fixer: socket failed"); return 1; }
  struct {
    unsigned char len, family;
    unsigned short port;
    unsigned int addr;
    char zero[8];
  } addr;
  memset(&addr, 0, sizeof addr);
  addr.len = 16;
  addr.family = 2;
  addr.port = (unsigned short)((PORT << 8) | (PORT >> 8));
  if (bind(s, &addr, 16) != 0) {
    notify("Saber Artwork Fixer: port %d busy (already running?)", PORT);
    close(s);
    return 1;
  }
  if (listen(s, 16) != 0) {
    notify("Saber Artwork Fixer: listen failed");
    close(s);
    return 1;
  }
  rescan();
  notify("Saber Tile Artwork Fixer: http://192.168.1.103:%d (%d tiles)",
         PORT, ntiles);
  log_line("start port=%d tiles=%d roots_ok=%d/%d",
           PORT, ntiles, scan_roots_ok, scan_roots_tried);
  for (;;) {
    int fd = accept(s, NULL, NULL);
    if (fd < 0) continue;
    handle_conn(fd);
  }
  return 0;
}
