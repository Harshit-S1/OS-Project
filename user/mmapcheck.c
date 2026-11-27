// mmapcheck: extended test-suite for Task 3 (mmap / munmap) on xv6.
//
// Every test runs in its OWN forked child, so a test that crashes (the
// kernel kills the process on an unexpected page fault) is reported as a
// failure instead of taking the whole suite down.
//
// Usage (inside xv6):
//   $ mmapcheck          run every automatic test
//   $ mmapcheck 12       run only test number 12
//   $ mmapcheck exec     run the "exec while mapped" test (may panic a buggy kernel,
//                        which is why it is not part of the default run)
//
// Test classes:
//   CORE     behaviour required by the project description
//   STRETCH  robustness / POSIX-like behaviour that the description does not
//            strictly demand but that real programs rely on
//
// Exit status convention inside a test child:
//   0  = pass,  1 = assertion failed,  -1 = killed by the kernel (bad trap)

#include "kernel/param.h"
#include "kernel/fcntl.h"
#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/riscv.h"
#include "user/user.h"

#define MAP_FAILED ((void *)-1)
#define MB (1024 * 1024)

#define FAIL(...)                                                              \
  do {                                                                         \
    printf("      reason: ");                                                  \
    printf(__VA_ARGS__);                                                       \
    printf("\n");                                                              \
    exit(1);                                                                   \
  } while (0)
#define CHECK(c, ...)                                                          \
  do {                                                                         \
    if (!(c))                                                                  \
      FAIL(__VA_ARGS__);                                                       \
  } while (0)
#define INFO(...)                                                              \
  do {                                                                         \
    printf("      info: ");                                                    \
    printf(__VA_ARGS__);                                                       \
    printf("\n");                                                              \
  } while (0)

// ---------------------------------------------------------------- helpers --

// deterministic, position-dependent byte pattern (different per seed)
static uchar
pats(int seed, uint64 o)
{
  return (uchar)((o * 31 + (o >> 12) * 17 + seed * 101 + 5) & 0xff);
}

static uchar rbuf[PGSIZE * 66]; // whole-file read buffer
static uchar model[PGSIZE * 66]; // expected file contents

static uint64 rng;
static uint
rnd(void)
{
  rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
  return (uint)(rng >> 33);
}

// create file `name` of `bytes` bytes filled with pats(seed, offset)
static void
mkpat(const char *name, int bytes, int seed)
{
  static uchar b[1024];
  int fd = open(name, O_CREATE | O_RDWR | O_TRUNC);
  if (fd < 0)
    FAIL("cannot create %s", name);
  for (int off = 0; off < bytes; off += 1024) {
    int n = bytes - off < 1024 ? bytes - off : 1024;
    for (int i = 0; i < n; i++)
      b[i] = pats(seed, off + i);
    if (write(fd, b, n) != n)
      FAIL("write to %s failed at offset %d (disk full / large-file bug?)", name,
           off);
  }
  close(fd);
}

// read whole file into rbuf, return its size
static int
slurp(const char *name)
{
  int fd = open(name, O_RDONLY);
  if (fd < 0)
    FAIL("cannot open %s for verification", name);
  int total = 0, n;
  while ((n = read(fd, rbuf + total, sizeof(rbuf) - total)) > 0)
    total += n;
  close(fd);
  return total;
}

static void
fill_model(int bytes, int seed)
{
  for (int i = 0; i < bytes; i++)
    model[i] = pats(seed, i);
}

// file must be exactly model[0..len)
static void
expect_file(const char *name, int len)
{
  int n = slurp(name);
  CHECK(n == len, "%s: size is %d, expected %d", name, n, len);
  for (int i = 0; i < len; i++)
    CHECK(rbuf[i] == model[i], "%s: byte %d is %d, expected %d", name, i, rbuf[i],
          model[i]);
}

static void
cleanup(void)
{
  unlink("mc_a");
  unlink("mc_b");
  unlink("mc_c");
  unlink("mc_d");
  unlink("mc_f");
  unlink("mc_big");
}

// Try to read (write=0) or write (write=1) one byte at `a` in a throw-away
// child.  Returns 1 if the access succeeded, 0 if the kernel killed the child.
// (A kernel message "usertrap(): unexpected scause" is EXPECTED when 0.)
static int
probe(volatile uchar *a, int write)
{
  int pid = fork();
  if (pid < 0)
    FAIL("fork failed in probe");
  if (pid == 0) {
    if (write)
      *a = 0x5a;
    else {
      volatile uchar c = *a;
      (void)c;
    }
    exit(0);
  }
  int st;
  wait(&st);
  return st == 0;
}

static void
check_page(uchar *p, int seed, int page)
{
  for (int i = 0; i < PGSIZE; i++) {
    uint64 o = (uint64)page * PGSIZE + i;
    CHECK(p[o] == pats(seed, o), "page %d byte %d: got %d expected %d", page, i,
          p[o], pats(seed, o));
  }
}

// ------------------------------------------------------------------ tests --

// 1. simplest possible mapping
static void
t_basic_ro(void)
{
  mkpat("mc_a", PGSIZE, 0);
  int fd = open("mc_a", O_RDONLY);
  uchar *p = mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE, fd, 0);
  CHECK(p != MAP_FAILED, "mmap returned MAP_FAILED");
  CHECK(((uint64)p & (PGSIZE - 1)) == 0, "address 0x%lx is not page aligned",
        (uint64)p);
  check_page(p, 0, 0);
  CHECK(munmap(p, PGSIZE) == 0, "munmap failed");
  close(fd);
  unlink("mc_a");
}

// 2. multi-page file, pages touched in scrambled order (lazy per-page faults)
static void
t_page_order(void)
{
  mkpat("mc_a", 8 * PGSIZE, 1);
  int fd = open("mc_a", O_RDONLY);
  uchar *p = mmap(0, 8 * PGSIZE, PROT_READ, MAP_PRIVATE, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  int order[8] = {7, 0, 5, 2, 6, 1, 4, 3};
  for (int i = 0; i < 8; i++)
    check_page(p, 1, order[i]);
  // second pass: pages are now resident, must still be right
  for (int i = 0; i < 8; i++)
    check_page(p, 1, i);
  CHECK(munmap(p, 8 * PGSIZE) == 0, "munmap failed");
  close(fd);
  unlink("mc_a");
}

// 3. many different `len` values, including non page multiples
static void
t_len_variants(void)
{
  mkpat("mc_a", 3 * PGSIZE, 2);
  int fd = open("mc_a", O_RDONLY);
  uint64 lens[] = {1, 100, 4095, 4096, 4097, 8191, 8192, 12288};
  for (int k = 0; k < 8; k++) {
    uint64 len = lens[k];
    uchar *p = mmap(0, len, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(p != MAP_FAILED, "mmap(len=%ld) failed", len);
    for (uint64 i = 0; i < len; i++)
      CHECK(p[i] == pats(2, i), "len=%ld byte %ld wrong", len, i);
    CHECK(munmap(p, len) == 0, "munmap(len=%ld) failed", len);
  }
  close(fd);
  unlink("mc_a");
}

// 4. len bigger than the file: tail of last page must read as zero
static void
t_len_gt_file(void)
{
  mkpat("mc_a", 6000, 3); // 1.46 pages
  int fd = open("mc_a", O_RDONLY);
  uchar *p = mmap(0, 4 * PGSIZE, PROT_READ, MAP_PRIVATE, fd, 0);
  CHECK(p != MAP_FAILED, "mmap(4 pages) of a 6000 byte file failed");
  for (int i = 0; i < 6000; i++)
    CHECK(p[i] == pats(3, i), "byte %d wrong", i);
  for (int i = 6000; i < 2 * PGSIZE; i++)
    CHECK(p[i] == 0, "byte %d past EOF (inside last file page) is %d, want 0", i,
          p[i]);
  int ok = probe(p + 3 * PGSIZE, 0);
  INFO("reading a whole page beyond EOF %s (zero-fill vs SIGBUS: both are acceptable)",
       ok ? "succeeds (zero-filled)" : "kills the process");
  CHECK(munmap(p, 4 * PGSIZE) == 0, "munmap failed");
  close(fd);
  unlink("mc_a");
}

// 5. laziness: three 64 MB mappings (192 MB > 128 MB of RAM) must succeed
static void
t_lazy_huge(void)
{
  mkpat("mc_a", PGSIZE, 4);
  int fd = open("mc_a", O_RDWR);
  uchar *m[3];
  for (int i = 0; i < 3; i++) {
    m[i] = mmap(0, 64 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(m[i] != MAP_FAILED,
          "mmap #%d of 64MB failed -> mmap is probably allocating eagerly", i);
  }
  for (int i = 0; i < 3; i++)
    for (int j = 0; j < 3; j++)
      if (i != j)
        CHECK(m[i] + 64 * MB <= m[j] || m[j] + 64 * MB <= m[i],
              "mappings %d and %d overlap", i, j);
  for (int i = 0; i < 3; i++) {
    CHECK(m[i][0] == pats(4, 0), "mapping %d: first byte wrong", i);
    uchar *mid = m[i] + 31 * MB + 17;
    CHECK(*mid == 0, "mapping %d: byte far beyond EOF should be 0", i);
    *mid = 77 + i;
    CHECK(*mid == 77 + i, "mapping %d: write to far page lost", i);
  }
  for (int i = 0; i < 3; i++)
    CHECK(munmap(m[i], 64 * MB) == 0, "munmap of 64MB mapping %d failed", i);
  close(fd);
  unlink("mc_a");
}

// 6. laziness with a real 1 MB file: touch only sparse pages
//    (needs Task 2A large files because 1 MB = 1024 blocks > 268)
static void
t_lazy_sparse_file(void)
{
  mkpat("mc_big", MB, 5);
  int fd = open("mc_big", O_RDONLY);
  uchar *p = mmap(0, MB, PROT_READ, MAP_PRIVATE, fd, 0);
  CHECK(p != MAP_FAILED, "mmap of 1MB file failed");
  int pages[] = {0, 1, 100, 255, 37, 200, 128, 254};
  for (int k = 0; k < 8; k++) {
    uint64 base = (uint64)pages[k] * PGSIZE;
    for (int i = 0; i < 64; i++)
      CHECK(p[base + i] == pats(5, base + i), "page %d byte %d wrong", pages[k], i);
    CHECK(p[base + PGSIZE - 1] == pats(5, base + PGSIZE - 1),
          "page %d last byte wrong", pages[k]);
  }
  CHECK(munmap(p, MB) == 0, "munmap failed");
  close(fd);
  unlink("mc_big");
}

// 7. MAP_PRIVATE: writes are visible locally, never reach the file or siblings
static void
t_private_isolation(void)
{
  mkpat("mc_a", 2 * PGSIZE, 6);
  int fd = open("mc_a", O_RDWR);
  int fd2 = open("mc_a", O_RDONLY);
  uchar *p = mmap(0, 2 * PGSIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  uchar *q = mmap(0, 2 * PGSIZE, PROT_READ, MAP_PRIVATE, fd2, 0);
  CHECK(p != MAP_FAILED && q != MAP_FAILED, "mmap failed");
  CHECK(p[0] == pats(6, 0), "read before write wrong"); // read-fault first ...
  p[0] = 'Z';                                           // ... then write-fault
  p[PGSIZE + 5] = 'Y';                                  // write-fault directly
  CHECK(p[0] == 'Z' && p[PGSIZE + 5] == 'Y', "private write not visible locally");
  CHECK(q[0] == pats(6, 0), "second private mapping saw first one's write");
  CHECK(q[PGSIZE + 5] == pats(6, PGSIZE + 5),
        "second private mapping saw first one's write (page 1)");
  CHECK(munmap(p, 2 * PGSIZE) == 0, "munmap p failed");
  CHECK(munmap(q, 2 * PGSIZE) == 0, "munmap q failed");
  close(fd);
  close(fd2);
  fill_model(2 * PGSIZE, 6);
  expect_file("mc_a", 2 * PGSIZE); // file must be untouched
  unlink("mc_a");
}

// 8. MAP_SHARED: writes reach the file on munmap (and nothing else changes)
static void
t_shared_writeback(void)
{
  mkpat("mc_a", 4 * PGSIZE, 7);
  fill_model(4 * PGSIZE, 7);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, 4 * PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  CHECK(p[3] == pats(7, 3), "read before write wrong"); // read then write
  uint64 offs[] = {0, PGSIZE - 1, PGSIZE, 2 * PGSIZE + 2048, 4 * PGSIZE - 1, 3};
  for (int k = 0; k < 6; k++) {
    p[offs[k]] = 200 + k;
    model[offs[k]] = 200 + k;
  }
  CHECK(munmap(p, 4 * PGSIZE) == 0, "munmap failed");
  close(fd);
  expect_file("mc_a", 4 * PGSIZE);
  unlink("mc_a");
}

// 9. re-mapping after write-back shows the new data; chained updates
static void
t_shared_remap(void)
{
  mkpat("mc_a", 2 * PGSIZE, 8);
  fill_model(2 * PGSIZE, 8);
  int fd = open("mc_a", O_RDWR);
  for (int round = 0; round < 5; round++) {
    uchar *p = mmap(0, 2 * PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED, "round %d: mmap failed", round);
    for (int i = 0; i < 2 * PGSIZE; i += 509)
      CHECK(p[i] == model[i], "round %d: byte %d is %d, expected %d", round, i, p[i],
            model[i]);
    for (int i = round; i < 2 * PGSIZE; i += 997) {
      p[i] = round * 40 + 1;
      model[i] = round * 40 + 1;
    }
    CHECK(munmap(p, 2 * PGSIZE) == 0, "round %d: munmap failed", round);
  }
  close(fd);
  expect_file("mc_a", 2 * PGSIZE);
  unlink("mc_a");
}

// 10. shared mapping whose len is NOT a page multiple: only [0,len) written back
static void
t_shared_sublen(void)
{
  mkpat("mc_a", 2 * PGSIZE, 9);
  fill_model(2 * PGSIZE, 9);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, 100, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(p != MAP_FAILED, "mmap(len=100) failed");
  for (int i = 0; i < 100; i++) {
    p[i] = 0xEE;
    model[i] = 0xEE;
  }
  CHECK(munmap(p, 100) == 0, "munmap(len=100) failed");
  close(fd);
  expect_file("mc_a", 2 * PGSIZE); // bytes 100.. untouched, size unchanged
  unlink("mc_a");
}

// 11. writes past EOF (inside the mapping) must never grow the file
static void
t_shared_past_eof(void)
{
  mkpat("mc_a", 6000, 10);
  fill_model(6000, 10);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, 2 * PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  p[100] = 'R';
  model[100] = 'R';
  p[7000] = 'Q'; // beyond EOF
  CHECK(p[7000] == 'Q', "write beyond EOF not visible in mapping");
  CHECK(munmap(p, 2 * PGSIZE) == 0, "munmap failed");
  close(fd);
  expect_file("mc_a", 6000);
  unlink("mc_a");
}

// 12. unmap the START of a region, then the rest
static void
t_munmap_start(void)
{
  mkpat("mc_a", 4 * PGSIZE, 11);
  fill_model(4 * PGSIZE, 11);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, 4 * PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  for (int i = 0; i < 4; i++) {
    p[i * PGSIZE] = 0x40 + i;
    model[i * PGSIZE] = 0x40 + i;
  }
  CHECK(munmap(p, 2 * PGSIZE) == 0, "munmap of first 2 pages failed");
  // remaining half still alive and correct
  CHECK(p[2 * PGSIZE] == 0x42 && p[3 * PGSIZE] == 0x43, "remaining pages lost");
  CHECK(p[2 * PGSIZE + 1] == pats(11, 2 * PGSIZE + 1), "remaining page data wrong");
  CHECK(probe(p, 0) == 0, "unmapped page 0 is still readable");
  CHECK(probe(p + PGSIZE, 0) == 0, "unmapped page 1 is still readable");
  // data of the unmapped half must already be in the file
  slurp("mc_a");
  CHECK(rbuf[0] == 0x40 && rbuf[PGSIZE] == 0x41,
        "write-back on partial munmap did not reach the file");
  CHECK(munmap(p + 2 * PGSIZE, 2 * PGSIZE) == 0, "munmap of remaining half failed");
  close(fd);
  expect_file("mc_a", 4 * PGSIZE);
  unlink("mc_a");
}

// 13. unmap the END of a region (one page at a time, then 2 pages at once)
static void
t_munmap_end(void)
{
  mkpat("mc_a", 6 * PGSIZE, 12);
  fill_model(6 * PGSIZE, 12);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, 6 * PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  for (int i = 0; i < 6; i++) {
    p[i * PGSIZE + 7] = 0x50 + i;
    model[i * PGSIZE + 7] = 0x50 + i;
  }
  CHECK(munmap(p + 5 * PGSIZE, PGSIZE) == 0, "munmap of last page failed");
  CHECK(probe(p + 5 * PGSIZE, 0) == 0, "last page still readable after munmap");
  CHECK(p[4 * PGSIZE + 7] == 0x54, "page 4 lost after unmapping page 5");
  CHECK(munmap(p + 3 * PGSIZE, 2 * PGSIZE) == 0, "munmap of pages 3-4 failed");
  CHECK(probe(p + 3 * PGSIZE, 0) == 0, "page 3 still readable after munmap");
  CHECK(p[2 * PGSIZE + 7] == 0x52 && p[7] == 0x50, "pages 0-2 lost");
  CHECK(munmap(p, 3 * PGSIZE) == 0, "munmap of the rest failed");
  close(fd);
  expect_file("mc_a", 6 * PGSIZE);
  unlink("mc_a");
}

// 14. munmap on pages that were never touched must not corrupt the file
static void
t_munmap_untouched(void)
{
  mkpat("mc_a", 4 * PGSIZE, 13);
  fill_model(4 * PGSIZE, 13);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, 4 * PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  p[PGSIZE + 1] = 0x99; // touch page 1 only
  model[PGSIZE + 1] = 0x99;
  CHECK(munmap(p, 4 * PGSIZE) == 0, "munmap failed");
  close(fd);
  expect_file("mc_a", 4 * PGSIZE);
  unlink("mc_a");
}

// 15. munmap with an unaligned LENGTH rounds up to whole pages
static void
t_munmap_unaligned_len(void)
{
  mkpat("mc_a", 3 * PGSIZE, 14);
  int fd = open("mc_a", O_RDONLY);
  uchar *p = mmap(0, 3 * PGSIZE, PROT_READ, MAP_PRIVATE, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  CHECK(munmap(p, 1) == 0, "munmap(len=1) failed");
  CHECK(probe(p, 0) == 0, "page 0 should be gone after munmap(p,1)");
  check_page(p, 14, 1);
  check_page(p, 14, 2);
  CHECK(munmap(p + PGSIZE, 2 * PGSIZE) == 0, "munmap of rest failed");
  close(fd);
  unlink("mc_a");
}

// 16. several files mapped at once, distinct non-overlapping ranges, slot reuse
static void
t_multi_files(void)
{
  const char *names[4] = {"mc_a", "mc_b", "mc_c", "mc_d"};
  int fds[4];
  uchar *p[4];
  for (int i = 0; i < 4; i++)
    mkpat(names[i], 2 * PGSIZE, 20 + i);
  for (int i = 0; i < 3; i++) {
    fds[i] = open(names[i], O_RDONLY);
    p[i] = mmap(0, 2 * PGSIZE, PROT_READ, MAP_PRIVATE, fds[i], 0);
    CHECK(p[i] != MAP_FAILED, "mmap of file %d failed", i);
  }
  for (int i = 0; i < 3; i++)
    for (int j = i + 1; j < 3; j++)
      CHECK(p[i] + 2 * PGSIZE <= p[j] || p[j] + 2 * PGSIZE <= p[i],
            "mappings %d and %d overlap", i, j);
  // interleaved reads
  for (int pg = 0; pg < 2; pg++)
    for (int i = 0; i < 3; i++)
      for (int k = 0; k < PGSIZE; k += 61) {
        uint64 o = (uint64)pg * PGSIZE + k;
        CHECK(p[i][o] == pats(20 + i, o), "file %d page %d byte %d wrong", i, pg, k);
      }
  // drop the middle-allocated one, map a 4th file, everything must stay right
  CHECK(munmap(p[1], 2 * PGSIZE) == 0, "munmap of mapping 1 failed");
  fds[3] = open(names[3], O_RDONLY);
  p[3] = mmap(0, 2 * PGSIZE, PROT_READ, MAP_PRIVATE, fds[3], 0);
  CHECK(p[3] != MAP_FAILED, "mmap of 4th file failed");
  CHECK(p[3] + 2 * PGSIZE <= p[0] || p[0] + 2 * PGSIZE <= p[3], "4th overlaps 0");
  CHECK(p[3] + 2 * PGSIZE <= p[2] || p[2] + 2 * PGSIZE <= p[3], "4th overlaps 2");
  check_page(p[0], 20, 1);
  check_page(p[2], 22, 0);
  check_page(p[3], 23, 0);
  check_page(p[3], 23, 1);
  for (int i = 0; i < 4; i++)
    close(fds[i]);
  for (int i = 0; i < 4; i++) {
    if (i == 1)
      continue;
    CHECK(munmap(p[i], 2 * PGSIZE) == 0, "final munmap %d failed", i);
  }
  for (int i = 0; i < 4; i++)
    unlink(names[i]);
}

// 17. fill all VMA slots (NVMA is 16 in your proc.h), release in odd orders, refill
static void
t_vma_slots(void)
{
  mkpat("mc_a", PGSIZE, 30);
  int fd = open("mc_a", O_RDONLY);
  uchar *p[16];
  for (int round = 0; round < 3; round++) {
    for (int i = 0; i < 16; i++) {
      p[i] = mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE, fd, 0);
      CHECK(p[i] != MAP_FAILED, "round %d: mapping #%d failed (>=16 must work)",
            round, i);
    }
    for (int i = 0; i < 16; i++)
      CHECK(p[i][0] == pats(30, 0), "round %d mapping %d wrong data", round, i);
    void *extra = mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE, fd, 0);
    if (round == 0)
      INFO("17th simultaneous mapping %s", extra == MAP_FAILED ? "fails cleanly" :
                                                                   "succeeds");
    if (extra != MAP_FAILED)
      munmap(extra, PGSIZE);
    if (round == 0) { // reverse order
      for (int i = 15; i >= 0; i--)
        CHECK(munmap(p[i], PGSIZE) == 0, "reverse munmap %d failed", i);
    } else if (round == 1) { // even then odd
      for (int i = 0; i < 16; i += 2)
        CHECK(munmap(p[i], PGSIZE) == 0, "even munmap %d failed", i);
      for (int i = 1; i < 16; i += 2)
        CHECK(munmap(p[i], PGSIZE) == 0, "odd munmap %d failed", i);
    } else {
      for (int i = 0; i < 16; i++)
        CHECK(munmap(p[i], PGSIZE) == 0, "forward munmap %d failed", i);
    }
  }
  close(fd);
  unlink("mc_a");
}

// 18. invalid arguments must return MAP_FAILED (and not leak VMA slots)
static void
t_bad_args(void)
{
  mkpat("mc_a", PGSIZE, 31);
  int ro = open("mc_a", O_RDONLY);
  int wo = open("mc_a", O_WRONLY);
  int rw = open("mc_a", O_RDWR);
  int closed = open("mc_a", O_RDWR);
  close(closed);
  int pp[2];
  pipe(pp);

  CHECK(mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE, -1, 0) == MAP_FAILED, "fd -1 accepted");
  CHECK(mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE, 99, 0) == MAP_FAILED, "fd 99 accepted");
  CHECK(mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE, closed, 0) == MAP_FAILED,
        "closed fd accepted");
  CHECK(mmap(0, PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0) == MAP_FAILED,
        "MAP_SHARED+PROT_WRITE accepted on O_RDONLY fd");
  CHECK(mmap(0, PGSIZE, PROT_WRITE, MAP_SHARED, ro, 0) == MAP_FAILED,
        "MAP_SHARED+PROT_WRITE(only) accepted on O_RDONLY fd");
  CHECK(mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE, wo, 0) == MAP_FAILED,
        "PROT_READ accepted on O_WRONLY fd");
  CHECK(mmap(0, PGSIZE, PROT_READ, MAP_SHARED, wo, 0) == MAP_FAILED,
        "PROT_READ|MAP_SHARED accepted on O_WRONLY fd");
  CHECK(mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE, pp[0], 0) == MAP_FAILED,
        "mmap of a pipe accepted");
  CHECK(mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE, 0, 0) == MAP_FAILED,
        "mmap of the console (fd 0) accepted");
  // legal: private writable mapping of a read-only file (copy-on-write semantics)
  uchar *p = mmap(0, PGSIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, ro, 0);
  CHECK(p != MAP_FAILED, "PROT_WRITE|MAP_PRIVATE on O_RDONLY fd must be allowed");
  p[0] = 1;
  CHECK(munmap(p, PGSIZE) == 0, "munmap failed");

  // optional behaviours (spec says "you can assume ...") -> informational only
  void *r = mmap(0, 0, PROT_READ, MAP_PRIVATE, ro, 0);
  INFO("len=0 -> %s", r == MAP_FAILED ? "MAP_FAILED" : "success");
  if (r != MAP_FAILED)
    munmap(r, PGSIZE);
  r = mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE | MAP_SHARED, ro, 0);
  INFO("flags=SHARED|PRIVATE -> %s", r == MAP_FAILED ? "MAP_FAILED" : "success");
  if (r != MAP_FAILED)
    munmap(r, PGSIZE);
  r = mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE, ro, PGSIZE);
  INFO("offset!=0 -> %s", r == MAP_FAILED ? "MAP_FAILED" : "success");
  if (r != MAP_FAILED)
    munmap(r, PGSIZE);

  // failed calls must not leak VMA slots: 100 failures, then 16 successes
  for (int i = 0; i < 100; i++)
    mmap(0, PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0);
  uchar *q[16];
  for (int i = 0; i < 16; i++) {
    q[i] = mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE, rw, 0);
    CHECK(q[i] != MAP_FAILED, "after failing calls, mapping #%d failed (slot leak)", i);
  }
  for (int i = 0; i < 16; i++)
    munmap(q[i], PGSIZE);
  close(ro);
  close(wo);
  close(rw);
  close(pp[0]);
  close(pp[1]);
  unlink("mc_a");
}

// 19. absurd lengths must fail instead of wrapping around
static void
t_len_overflow(void)
{
  mkpat("mc_a", PGSIZE, 32);
  int fd = open("mc_a", O_RDWR);
  uint64 bad[] = {(uint64)-1, (uint64)-4095, (uint64)-4096 + 1, 1ULL << 63,
                  1ULL << 40, 1ULL << 38};
  for (int i = 0; i < 6; i++) {
    void *r = mmap(0, bad[i], PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(r == MAP_FAILED, "mmap(len=0x%lx) succeeded, must fail (PGROUNDUP overflow?)",
          bad[i]);
  }
  uchar *p = mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE, fd, 0);
  CHECK(p != MAP_FAILED, "normal mmap failed after absurd ones");
  CHECK(p[0] == pats(32, 0), "data wrong");
  munmap(p, PGSIZE);
  close(fd);
  unlink("mc_a");
}

// 20. PROT_WRITE without PROT_READ (RISC-V forbids W-only PTEs: kernel must add R)
static void
t_prot_write_only(void)
{
  mkpat("mc_a", 2 * PGSIZE, 33);
  fill_model(2 * PGSIZE, 33);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, 2 * PGSIZE, PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(p != MAP_FAILED, "mmap(PROT_WRITE, MAP_SHARED) failed");
  p[3] = 'W';
  model[3] = 'W';
  p[PGSIZE + 9] = 'V';
  model[PGSIZE + 9] = 'V';
  CHECK(munmap(p, 2 * PGSIZE) == 0, "munmap failed");
  close(fd);
  expect_file("mc_a", 2 * PGSIZE);
  unlink("mc_a");
}

// 21. writing through a PROT_READ mapping must kill the process, data untouched
static void
t_ro_write_kills(void)
{
  mkpat("mc_a", PGSIZE, 34);
  fill_model(PGSIZE, 34);
  int fd = open("mc_a", O_RDWR);
  uchar *s = mmap(0, PGSIZE, PROT_READ, MAP_SHARED, fd, 0);
  uchar *q = mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE, fd, 0);
  CHECK(s != MAP_FAILED && q != MAP_FAILED, "mmap failed");
  CHECK(s[0] == pats(34, 0) && q[0] == pats(34, 0), "read wrong");
  CHECK(probe(s, 1) == 0, "store through PROT_READ|MAP_SHARED was allowed");
  CHECK(probe(q, 1) == 0, "store through PROT_READ|MAP_PRIVATE was allowed");
  CHECK(munmap(s, PGSIZE) == 0 && munmap(q, PGSIZE) == 0, "munmap failed");
  close(fd);
  expect_file("mc_a", PGSIZE);
  unlink("mc_a");
}

// 22. accessing a mapping's last page bytes beyond `len` (page granularity)
static void
t_page_granularity(void)
{
  mkpat("mc_a", PGSIZE, 35);
  int fd = open("mc_a", O_RDONLY);
  uchar *p = mmap(0, 100, PROT_READ, MAP_PRIVATE, fd, 0);
  CHECK(p != MAP_FAILED, "mmap(len=100) failed");
  CHECK(p[99] == pats(35, 99), "byte 99 wrong");
  CHECK(probe(p + 100, 0) == 1, "byte 100 (same page as the mapping) kills the process");
  CHECK(probe(p + PGSIZE - 1, 0) == 1, "last byte of the page kills the process");
  munmap(p, 100);
  close(fd);
  unlink("mc_a");
}

// 23. mapping outlives fd and unlink (VMA must hold its own file reference)
static void
t_unlink_close(void)
{
  mkpat("mc_a", 3 * PGSIZE, 36);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, 3 * PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  close(fd);
  unlink("mc_a");
  check_page(p, 36, 2); // first touch happens AFTER close + unlink
  p[5] = 'U';
  CHECK(p[5] == 'U', "write lost");
  CHECK(munmap(p, 3 * PGSIZE) == 0, "munmap failed");
  mkpat("mc_a", PGSIZE, 37); // same name again must work cleanly
  unlink("mc_a");
}

// 24. child inherits the mapping and can read all of it
static void
t_fork_child_reads(void)
{
  mkpat("mc_a", 4 * PGSIZE, 40);
  int fd = open("mc_a", O_RDONLY);
  uchar *p = mmap(0, 4 * PGSIZE, PROT_READ, MAP_PRIVATE, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  close(fd);
  int pid = fork();
  if (pid == 0) {
    for (int pg = 3; pg >= 0; pg--)
      check_page(p, 40, pg);
    exit(0);
  }
  int st;
  wait(&st);
  CHECK(st == 0, "child failed to read inherited mapping (status %d)", st);
  check_page(p, 40, 0); // parent still fine
  check_page(p, 40, 3);
  CHECK(munmap(p, 4 * PGSIZE) == 0, "munmap failed");
  unlink("mc_a");
}

// 25. MAP_PRIVATE after fork: child's writes never leak to parent or file
static void
t_fork_private_isolation(void)
{
  mkpat("mc_a", 2 * PGSIZE, 41);
  fill_model(2 * PGSIZE, 41);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, 2 * PGSIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  int pid = fork();
  if (pid == 0) {
    p[0] = 'C';
    p[PGSIZE] = 'C';
    if (p[0] != 'C')
      exit(2);
    exit(0);
  }
  int st;
  wait(&st);
  CHECK(st == 0, "child failed (status %d)", st);
  CHECK(p[0] == pats(41, 0), "child's private write leaked into parent (page 0)");
  CHECK(p[PGSIZE] == pats(41, PGSIZE), "child's private write leaked into parent (page 1)");
  CHECK(munmap(p, 2 * PGSIZE) == 0, "munmap failed");
  close(fd);
  expect_file("mc_a", 2 * PGSIZE);
  unlink("mc_a");
}

// 26. (STRETCH) fork copies the parent's *already modified* private pages
static void
t_fork_private_inherits(void)
{
  mkpat("mc_a", 2 * PGSIZE, 42);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, 2 * PGSIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  p[0] = 'P'; // modify BEFORE fork
  int pid = fork();
  if (pid == 0) {
    if (p[0] != 'P')
      FAIL("child sees %d at p[0], parent had stored 'P' before fork()", p[0]);
    exit(0);
  }
  int st;
  wait(&st);
  CHECK(st == 0, "child did not inherit parent's private modification (status %d)", st);
  munmap(p, 2 * PGSIZE);
  close(fd);
  unlink("mc_a");
}

// 27. MAP_SHARED + fork: child modifies, exits (no munmap); parent sees it
static void
t_fork_shared_disjoint(void)
{
  mkpat("mc_a", 2 * PGSIZE, 43);
  fill_model(2 * PGSIZE, 43);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, 2 * PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  close(fd);
  int pid = fork();
  if (pid == 0) {
    p[10] = 'C';
    p[PGSIZE + 10] = 'D';
    exit(0); // exit() must write back
  }
  int st;
  wait(&st);
  CHECK(st == 0, "child failed (status %d)", st);
  model[10] = 'C';
  model[PGSIZE + 10] = 'D';
  CHECK(p[10] == 'C', "parent does not see child's shared write at p[10]");
  p[20] = 'P';
  model[20] = 'P';
  CHECK(munmap(p, 2 * PGSIZE) == 0, "munmap failed");
  expect_file("mc_a", 2 * PGSIZE);
  unlink("mc_a");
}

// 28. (STRETCH) parent writes BEFORE fork, child writes elsewhere on the same page.
//     With real shared memory both writes survive.
static void
t_fork_shared_same_page(void)
{
  mkpat("mc_a", PGSIZE, 44);
  fill_model(PGSIZE, 44);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  close(fd);
  p[0] = 'P'; // parent touches page first
  model[0] = 'P';
  int pid = fork();
  if (pid == 0) {
    if (p[0] != 'P')
      FAIL("child does not see parent's pre-fork shared write (got %d)", p[0]);
    p[10] = 'C';
    exit(0);
  }
  int st;
  wait(&st);
  CHECK(st == 0, "child failed (status %d)", st);
  model[10] = 'C';
  CHECK(p[10] == 'C', "parent does not see child's write at p[10] (got %d)", p[10]);
  CHECK(munmap(p, PGSIZE) == 0, "munmap failed");
  expect_file("mc_a", PGSIZE);
  unlink("mc_a");
}

// 29. reference counting: parent unmaps + closes first, child touches afterwards
static void
t_fork_refcount(void)
{
  mkpat("mc_a", 2 * PGSIZE, 45);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, 2 * PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  int sync[2];
  pipe(sync);
  int pid = fork();
  if (pid == 0) {
    char c;
    close(fd);
    read(sync[0], &c, 1); // wait until parent unmapped everything
    for (int i = 0; i < 64; i++)
      if (p[i] != pats(45, i))
        exit(2);
    p[PGSIZE + 3] = 'Z';
    exit(0);
  }
  CHECK(munmap(p, 2 * PGSIZE) == 0, "parent munmap failed");
  close(fd);
  write(sync[1], "x", 1);
  int st;
  wait(&st);
  CHECK(st == 0, "child could not use its inherited mapping after parent unmapped (status %d)",
        st);
  fill_model(2 * PGSIZE, 45);
  model[PGSIZE + 3] = 'Z';
  expect_file("mc_a", 2 * PGSIZE);
  close(sync[0]);
  close(sync[1]);
  unlink("mc_a");
}

// 30. file-table leaks: map/close/unmap 250x, and 150 children exiting while mapped
//     (NFILE is 100, so any leak shows up as a failing open())
static void
t_no_file_leak(void)
{
  mkpat("mc_a", PGSIZE, 50);
  for (int i = 0; i < 250; i++) {
    int fd = open("mc_a", O_RDWR);
    CHECK(fd >= 0, "open failed at iteration %d: file table leak", i);
    uchar *p = mmap(0, PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED, "mmap failed at iteration %d", i);
    close(fd);
    CHECK(p[1] == pats(50, 1), "iteration %d: wrong data", i);
    CHECK(munmap(p, PGSIZE) == 0, "munmap failed at iteration %d", i);
  }
  for (int i = 0; i < 150; i++) {
    int pid = fork();
    if (pid == 0) {
      int fd = open("mc_a", O_RDONLY);
      if (fd < 0)
        exit(2);
      uchar *p = mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE, fd, 0);
      if (p == MAP_FAILED)
        exit(3);
      close(fd);
      exit(0); // no munmap
    }
    int st;
    wait(&st);
    CHECK(st == 0, "child %d exit status %d (file refs leaked on exit?)", i, st);
  }
  int fd = open("mc_a", O_RDONLY);
  CHECK(fd >= 0, "open fails after children exited: file refs leaked on exit()");
  close(fd);
  unlink("mc_a");
}

// 31. physical page leaks: touch 1 MB 140 times (>128 MB total) with explicit
//     munmap, then in 140 children that just exit()
static void
t_no_page_leak(void)
{
  mkpat("mc_a", PGSIZE, 51);
  int fd = open("mc_a", O_RDWR);
  for (int i = 0; i < 140; i++) {
    uchar *p = mmap(0, MB, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(p != MAP_FAILED, "iteration %d: mmap failed", i);
    for (int o = 0; o < MB; o += PGSIZE)
      p[o] = 1;
    CHECK(munmap(p, MB) == 0, "iteration %d: munmap failed", i);
  }
  for (int i = 0; i < 140; i++) {
    int pid = fork();
    if (pid == 0) {
      uchar *p = mmap(0, MB, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
      if (p == MAP_FAILED)
        exit(2);
      for (int o = 0; o < MB; o += PGSIZE)
        p[o] = 1;
      exit(0); // pages must be freed by exit()
    }
    int st;
    wait(&st);
    CHECK(st == 0, "child %d status %d: pages not freed by exit()/munmap()", i, st);
  }
  close(fd);
  unlink("mc_a");
}

// 32. exit() writes back several shared mappings (page-aligned and unaligned len)
static void
t_exit_writeback(void)
{
  mkpat("mc_a", 2 * PGSIZE, 60);
  mkpat("mc_b", 2 * PGSIZE, 61);
  int pid = fork();
  if (pid == 0) {
    int a = open("mc_a", O_RDWR);
    int b = open("mc_b", O_RDWR);
    uchar *p = mmap(0, 2 * PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, a, 0);
    uchar *q = mmap(0, 100, PROT_READ | PROT_WRITE, MAP_SHARED, b, 0);
    if (p == MAP_FAILED || q == MAP_FAILED)
      exit(2);
    close(a);
    close(b);
    p[1] = 'a';
    p[PGSIZE + 1] = 'b';
    q[2] = 'c';
    exit(0);
  }
  int st;
  wait(&st);
  CHECK(st == 0, "child failed (status %d)", st);
  fill_model(2 * PGSIZE, 60);
  model[1] = 'a';
  model[PGSIZE + 1] = 'b';
  expect_file("mc_a", 2 * PGSIZE);
  fill_model(2 * PGSIZE, 61);
  model[2] = 'c';
  expect_file("mc_b", 2 * PGSIZE);
  unlink("mc_a");
  unlink("mc_b");
}

// 33. exit() after a partial munmap still writes back the remaining part
static void
t_exit_after_partial(void)
{
  mkpat("mc_a", 4 * PGSIZE, 62);
  int pid = fork();
  if (pid == 0) {
    int a = open("mc_a", O_RDWR);
    uchar *p = mmap(0, 4 * PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, a, 0);
    if (p == MAP_FAILED)
      exit(2);
    close(a);
    for (int i = 0; i < 4; i++)
      p[i * PGSIZE + 1] = 'k' + i;
    if (munmap(p, PGSIZE) != 0)
      exit(3);
    if (munmap(p + 3 * PGSIZE, PGSIZE) != 0)
      exit(4);
    exit(0); // pages 1 and 2 are written back here
  }
  int st;
  wait(&st);
  CHECK(st == 0, "child failed (status %d)", st);
  fill_model(4 * PGSIZE, 62);
  for (int i = 0; i < 4; i++)
    model[i * PGSIZE + 1] = 'k' + i;
  expect_file("mc_a", 4 * PGSIZE);
  unlink("mc_a");
}

// 34. kernel copyin()/copyout() on lazily mapped pages that are already resident
static void
t_syscall_touched(void)
{
  mkpat("mc_a", 2 * PGSIZE, 70);
  fill_model(2 * PGSIZE, 70);
  int fd = open("mc_a", O_RDONLY);
  uchar *p = mmap(0, 2 * PGSIZE, PROT_READ, MAP_PRIVATE, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  CHECK(p[0] == model[0] && p[PGSIZE] == model[PGSIZE], "read wrong");
  int out = open("mc_b", O_CREATE | O_WRONLY | O_TRUNC);
  int n = write(out, p, 2 * PGSIZE);
  CHECK(n == 2 * PGSIZE, "write() from resident mapped pages returned %d", n);
  close(out);
  expect_file("mc_b", 2 * PGSIZE);
  munmap(p, 2 * PGSIZE);
  close(fd);
  unlink("mc_a");
  unlink("mc_b");
}

// 35. (STRETCH) write() with a source buffer in a mapping that was never touched
static void
t_syscall_write_untouched(void)
{
  mkpat("mc_a", 2 * PGSIZE, 71);
  fill_model(2 * PGSIZE, 71);
  int fd = open("mc_a", O_RDONLY);
  uchar *p = mmap(0, 2 * PGSIZE, PROT_READ, MAP_PRIVATE, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  int out = open("mc_b", O_CREATE | O_WRONLY | O_TRUNC);
  int n = write(out, p, 2 * PGSIZE); // kernel copyin hits non-resident mapped pages
  CHECK(n == 2 * PGSIZE,
        "write(fd, <untouched mmap region>, 8192) returned %d (copyin cannot fault mmap pages in)",
        n);
  close(out);
  expect_file("mc_b", 2 * PGSIZE);
  munmap(p, 2 * PGSIZE);
  close(fd);
  unlink("mc_a");
  unlink("mc_b");
}

// 36. (STRETCH) read() into a mapping that was never touched
static void
t_syscall_read_untouched(void)
{
  mkpat("mc_a", 2 * PGSIZE, 72);
  mkpat("mc_b", 2 * PGSIZE, 73);
  int src = open("mc_a", O_RDONLY);
  int fd = open("mc_b", O_RDWR);
  uchar *p = mmap(0, 2 * PGSIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  int n = read(src, p, 2 * PGSIZE); // kernel copyout into non-resident mapped pages
  CHECK(n == 2 * PGSIZE,
        "read(fd, <untouched mmap region>, 8192) returned %d (copyout cannot fault mmap pages in)",
        n);
  for (int i = 0; i < 2 * PGSIZE; i += 97)
    CHECK(p[i] == pats(72, i), "byte %d wrong after read()", i);
  munmap(p, 2 * PGSIZE);
  close(fd);
  close(src);
  unlink("mc_a");
  unlink("mc_b");
}

// 37. (STRETCH) a page that was only READ must not be written back on munmap
static void
t_clean_page_not_written(void)
{
  mkpat("mc_a", PGSIZE, 74);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  CHECK(p[0] == pats(74, 0), "read wrong"); // page is now resident but clean
  int w = open("mc_a", O_RDWR);
  CHECK(write(w, "ZZZZ", 4) == 4, "write() failed"); // somebody else updates the file
  close(w);
  CHECK(munmap(p, PGSIZE) == 0, "munmap failed"); // must NOT revert it with stale data
  close(fd);
  slurp("mc_a");
  CHECK(rbuf[0] == 'Z' && rbuf[3] == 'Z',
        "munmap wrote a never-modified (clean) page back and reverted newer file data");
  unlink("mc_a");
}

// 38. mmap together with sbrk / malloc: regions must not disturb each other
static void
t_sbrk_interplay(void)
{
  mkpat("mc_a", 2 * PGSIZE, 80);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, 2 * PGSIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  p[1] = 9;
  uchar *h = (uchar *)sbrk(MB);
  CHECK(h != (uchar *)SBRK_ERROR, "sbrk(1MB) failed");
  for (int o = 0; o < MB; o += PGSIZE)
    h[o] = o / PGSIZE;
  CHECK(h + MB <= p, "heap [%lx..) overlaps mapping at %lx", (uint64)h, (uint64)p);
  CHECK(p[1] == 9 && p[0] == pats(80, 0) && p[PGSIZE + 2] == pats(80, PGSIZE + 2),
        "mapping damaged by sbrk growth");
  for (int o = 0; o < MB; o += PGSIZE)
    CHECK(h[o] == (uchar)(o / PGSIZE), "heap damaged at page %d", o / PGSIZE);
  sbrk(-MB);
  CHECK(p[1] == 9 && p[PGSIZE + 2] == pats(80, PGSIZE + 2), "mapping damaged by sbrk shrink");
  uchar *m = malloc(100000);
  CHECK(m != 0, "malloc failed");
  memset(m, 0xAB, 100000);
  CHECK(p[1] == 9 && p[2] == pats(80, 2), "mapping damaged by malloc");
  free(m);
  // lazy sbrk then mmap: new mapping must be placed above the (lazy) heap
  char *lh = sbrklazy(8 * MB);
  CHECK(lh != SBRK_ERROR, "sbrklazy failed");
  uchar *p2 = mmap(0, PGSIZE, PROT_READ, MAP_PRIVATE, fd, 0);
  CHECK(p2 != MAP_FAILED, "mmap after sbrklazy failed");
  CHECK((uchar *)lh + 8 * MB <= p2, "mapping placed inside lazy heap");
  lh[5 * MB] = 1; // lazy heap page fault must still work
  CHECK(lh[5 * MB] == 1, "lazy heap broken");
  CHECK(p2[0] == pats(80, 0), "mapping wrong");
  munmap(p, 2 * PGSIZE);
  munmap(p2, PGSIZE);
  close(fd);
  unlink("mc_a");
}

// 39. large shared mapping, every byte rewritten (64 pages = 256 KB)
static void
t_full_rewrite(void)
{
  mkpat("mc_a", 64 * PGSIZE, 90);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, 64 * PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  close(fd);
  for (int i = 0; i < 64 * PGSIZE; i++) {
    p[i] = pats(91, i);
    model[i] = pats(91, i);
  }
  CHECK(munmap(p, 64 * PGSIZE) == 0, "munmap failed");
  expect_file("mc_a", 64 * PGSIZE);
  unlink("mc_a");
}

// 40. randomized model-based test: random shared writes + random partial munmaps
//     from either end; the final file must equal the shadow copy.  5 seeds.
static void
t_fuzz(void)
{
  for (int seed = 1; seed <= 5; seed++) {
    rng = (uint64)seed * 7919;
    int npg = 32;
    int flen = npg * PGSIZE;
    uint64 mlen = flen - 777; // deliberately not page aligned
    mkpat("mc_f", flen, seed);
    fill_model(flen, seed);
    int fd = open("mc_f", O_RDWR);
    uchar *p = mmap(0, mlen, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED, "seed %d: mmap failed", seed);
    close(fd);
    int lo = 0, hi = npg;
    while (lo < hi) {
      uint64 top = (uint64)hi * PGSIZE;
      if (top > mlen)
        top = mlen;
      uint64 base = (uint64)lo * PGSIZE;
      uint64 span = top - base;
      for (int k = 0; k < 200; k++) {
        uint64 off = base + rnd() % span;
        if (rnd() % 3 == 0) {
          CHECK(p[off] == model[off], "seed %d: read at %ld got %d expected %d", seed,
                off, p[off], model[off]);
        } else {
          uchar v = rnd();
          p[off] = v;
          model[off] = v;
        }
      }
      int rem = hi - lo;
      int k = 1 + rnd() % rem;
      if (rnd() & 1) {
        CHECK(munmap(p + (uint64)lo * PGSIZE, (uint64)k * PGSIZE) == 0,
              "seed %d: munmap of first %d pages (lo=%d hi=%d) failed", seed, k, lo, hi);
        lo += k;
      } else {
        CHECK(munmap(p + (uint64)(hi - k) * PGSIZE, (uint64)k * PGSIZE) == 0,
              "seed %d: munmap of last %d pages (lo=%d hi=%d) failed", seed, k, lo, hi);
        hi -= k;
      }
    }
    expect_file("mc_f", flen);
    unlink("mc_f");
  }
}

// 41. (manual) exec() while holding a touched mapping must not crash the kernel
static void
t_exec(void)
{
  mkpat("mc_a", PGSIZE, 95);
  int fd = open("mc_a", O_RDWR);
  uchar *p = mmap(0, 2 * PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(p != MAP_FAILED, "mmap failed");
  p[0] = 1; // make sure the page is resident
  char *argv[] = {"echo", "exec-with-live-mapping: ok", 0};
  exec("echo", argv);
  FAIL("exec returned");
}

// ----------------------------------------------------------------- runner --

enum { CORE = 0, STRETCH = 1, MANUAL = 2 };

struct test {
  const char *name;
  void (*fn)(void);
  int kind;
};

static struct test tests[] = {
    {"basic read-only mapping", t_basic_ro, CORE},
    {"scrambled page access order", t_page_order, CORE},
    {"many len values (incl. non-page-multiples)", t_len_variants, CORE},
    {"len larger than file, zero fill", t_len_gt_file, CORE},
    {"lazy: three 64MB mappings (> RAM)", t_lazy_huge, CORE},
    {"lazy: sparse access of 1MB file", t_lazy_sparse_file, CORE},
    {"MAP_PRIVATE isolation", t_private_isolation, CORE},
    {"MAP_SHARED write-back on munmap", t_shared_writeback, CORE},
    {"MAP_SHARED remap x5 chained updates", t_shared_remap, CORE},
    {"MAP_SHARED with len=100 (sub-page)", t_shared_sublen, CORE},
    {"MAP_SHARED writes past EOF don't grow file", t_shared_past_eof, CORE},
    {"munmap from the START", t_munmap_start, CORE},
    {"munmap from the END", t_munmap_end, CORE},
    {"munmap of never-touched pages", t_munmap_untouched, CORE},
    {"munmap with unaligned length", t_munmap_unaligned_len, CORE},
    {"several files mapped at once", t_multi_files, CORE},
    {"fill/release all VMA slots", t_vma_slots, CORE},
    {"invalid arguments", t_bad_args, CORE},
    {"absurd len values (overflow)", t_len_overflow, CORE},
    {"PROT_WRITE only (no PROT_READ)", t_prot_write_only, CORE},
    {"store via PROT_READ mapping kills process", t_ro_write_kills, CORE},
    {"access beyond len inside last page", t_page_granularity, STRETCH},
    {"mapping survives close() + unlink()", t_unlink_close, CORE},
    {"fork: child reads inherited mapping", t_fork_child_reads, CORE},
    {"fork: MAP_PRIVATE isolation", t_fork_private_isolation, CORE},
    {"fork: child inherits parent's private edits", t_fork_private_inherits, STRETCH},
    {"fork: MAP_SHARED disjoint writes + exit write-back", t_fork_shared_disjoint, CORE},
    {"fork: MAP_SHARED writes on the same page", t_fork_shared_same_page, STRETCH},
    {"fork: file reference counting", t_fork_refcount, CORE},
    {"no struct file leak (munmap and exit paths)", t_no_file_leak, CORE},
    {"no physical page leak (munmap and exit paths)", t_no_page_leak, CORE},
    {"exit() writes back multiple shared mappings", t_exit_writeback, CORE},
    {"exit() after partial munmaps", t_exit_after_partial, CORE},
    {"write() from resident mapped pages", t_syscall_touched, CORE},
    {"write() from UNTOUCHED mapped pages", t_syscall_write_untouched, STRETCH},
    {"read() into UNTOUCHED mapped pages", t_syscall_read_untouched, STRETCH},
    {"clean page is not written back", t_clean_page_not_written, STRETCH},
    {"interplay with sbrk / sbrklazy / malloc", t_sbrk_interplay, CORE},
    {"rewrite all 64 pages of a shared mapping", t_full_rewrite, CORE},
    {"randomized model-based fuzz (5 seeds)", t_fuzz, CORE},
    {"exec() while mapped  [run: mmapcheck exec]", t_exec, MANUAL},
};

#define NTESTS ((int)(sizeof(tests) / sizeof(tests[0])))

int
main(int argc, char *argv[])
{
  int only = 0;
  if (argc > 1) {
    if (strcmp(argv[1], "exec") == 0)
      only = NTESTS; // the manual test is always last
    else
      only = atoi(argv[1]);
    if (only < 1 || only > NTESTS) {
      printf("usage: mmapcheck [test-number | exec]   (1..%d)\n", NTESTS);
      exit(1);
    }
  }

  int cp = 0, cf = 0, sp = 0, sf = 0;
  for (int i = 0; i < NTESTS; i++) {
    int num = i + 1;
    if (only ? num != only : tests[i].kind == MANUAL)
      continue;
    cleanup();
    printf("[RUN ] T%d %s%s\n", num, tests[i].name,
           tests[i].kind == STRETCH ? "  <STRETCH>" : "");
    int pid = fork();
    if (pid < 0) {
      printf("fork failed\n");
      exit(1);
    }
    if (pid == 0) {
      tests[i].fn();
      exit(0);
    }
    int st;
    wait(&st);
    cleanup();
    if (st == 0) {
      printf("[PASS] T%d\n", num);
      if (tests[i].kind == STRETCH)
        sp++;
      else
        cp++;
    } else {
      if (st == -1)
        printf("[FAIL] T%d  (process was KILLED by the kernel: unexpected trap)\n", num);
      else
        printf("[FAIL] T%d  (exit status %d)\n", num, st);
      if (tests[i].kind == STRETCH)
        sf++;
      else
        cf++;
    }
  }
  printf("\n==== SUMMARY ====\n");
  printf("CORE    : %d passed, %d failed\n", cp, cf);
  printf("STRETCH : %d passed, %d failed\n", sp, sf);
  printf("MMAPCHECK DONE core_fail=%d stretch_fail=%d\n", cf, sf);
  exit(cf ? 1 : 0);
}
