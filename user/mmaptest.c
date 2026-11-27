#include "kernel/param.h"
#include "kernel/fcntl.h"
#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/riscv.h"
#include "user/user.h"

#define MAP_FAILED ((void*)-1)

static char buf[PGSIZE];

void
make_file(const char *name, char fill, int pages)
{
  int fd = open(name, O_CREATE | O_RDWR | O_TRUNC);
  memset(buf, fill, PGSIZE);
  for(int i = 0; i < pages; i++)
    write(fd, buf, PGSIZE);
  close(fd);
}

int
main(void)
{
  const char *f = "mmap.dur";

  // 1. Basic read-only mmap + lazy loading + munmap
  make_file(f, 'A', 2);
  int fd = open(f, O_RDONLY);
  char *p = mmap(0, 2 * PGSIZE, PROT_READ, MAP_PRIVATE, fd, 0);
  if(p == MAP_FAILED){ printf("FAIL: basic mmap\n"); exit(1); }
  if(p[0] != 'A' || p[PGSIZE] != 'A'){ printf("FAIL: wrong data\n"); exit(1); }
  // MAP_SHARED + PROT_WRITE on O_RDONLY fd must fail
  if(mmap(0, PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) != MAP_FAILED){
    printf("FAIL: allowed MAP_SHARED write on O_RDONLY\n");
    exit(1);
  }
  close(fd);
  if(munmap(p, 2 * PGSIZE) != 0){ printf("FAIL: munmap\n"); exit(1); }
  printf("test1 (read + perms) passed\n");

  // 2. MAP_PRIVATE writes must NOT modify file
  fd = open(f, O_RDWR);
  p = mmap(0, 2 * PGSIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
  if(p == MAP_FAILED){ printf("FAIL: MAP_PRIVATE mmap\n"); exit(1); }
  p[0] = 'Z';
  p[PGSIZE] = 'Z';
  if(munmap(p, 2 * PGSIZE) != 0){ printf("FAIL: MAP_PRIVATE munmap\n"); exit(1); }
  read(fd, buf, PGSIZE);
  if(buf[0] != 'A'){ printf("FAIL: MAP_PRIVATE wrote back to file\n"); exit(1); }
  close(fd);
  printf("test2 (MAP_PRIVATE) passed\n");

  // 3. MAP_SHARED write-back + partial munmap (start then end)
  fd = open(f, O_RDWR);
  p = mmap(0, 2 * PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if(p == MAP_FAILED){ printf("FAIL: MAP_SHARED mmap\n"); exit(1); }
  p[0] = 'X';
  p[PGSIZE] = 'Y';
  if(munmap(p, PGSIZE) != 0){ printf("FAIL: partial munmap start\n"); exit(1); }
  if(munmap(p + PGSIZE, PGSIZE) != 0){ printf("FAIL: partial munmap end\n"); exit(1); }
  close(fd);

  fd = open(f, O_RDONLY);
  read(fd, buf, PGSIZE);
  if(buf[0] != 'X'){ printf("FAIL: page 0 not written back\n"); exit(1); }
  read(fd, buf, PGSIZE);
  if(buf[0] != 'Y'){ printf("FAIL: page 1 not written back\n"); exit(1); }
  close(fd);
  printf("test3 (MAP_SHARED + partial munmap) passed\n");

  // 4. fork() preserves mappings + exit() writes back MAP_SHARED
  fd = open(f, O_RDWR);
  p = mmap(0, PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  int pid = fork();
  if(pid == 0){
    if(p[0] != 'X'){ printf("FAIL: child read wrong byte\n"); exit(1); }
    p[10] = 'K';
    exit(0); // exit() must write back MAP_SHARED without explicit munmap
  }
  int status;
  wait(&status);
  if(status != 0){ printf("FAIL: child exited with error\n"); exit(1); }
  munmap(p, PGSIZE);

  fd = open(f, O_RDONLY);
  read(fd, buf, PGSIZE);
  close(fd);
  if(buf[10] != 'K'){ printf("FAIL: exit() did not write back MAP_SHARED\n"); exit(1); }
  unlink(f);
  printf("test4 (fork + exit write-back) passed\n");

  printf("ALL MMAP TESTS PASSED\n");
  exit(0);
}