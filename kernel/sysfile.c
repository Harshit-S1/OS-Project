//
// File-system system calls.
// Mostly argument checking, since we don't trust
// user code, and calls into file.c and fs.c.
//

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "fcntl.h"
#include "memlayout.h"

// Fetch the nth word-sized system call argument as a file descriptor
// and return both the descriptor and the corresponding struct file.
static int
argfd(int n, int *pfd, struct file **pf)
{
  int fd;
  struct file *f;

  argint(n, &fd);
  if (fd < 0 || fd >= NOFILE || (f = myproc()->ofile[fd]) == 0)
    return -1;
  if (pfd)
    *pfd = fd;
  if (pf)
    *pf = f;
  return 0;
}

// Allocate a file descriptor for the given file.
// Takes over file reference from caller on success.
static int
fdalloc(struct file *f)
{
  int fd;
  struct proc *p = myproc();

  for (fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd] == 0) {
      p->ofile[fd] = f;
      return fd;
    }
  }
  return -1;
}

uint64
sys_dup(void)
{
  struct file *f;
  int fd;

  if (argfd(0, 0, &f) < 0)
    return -1;
  if ((fd = fdalloc(f)) < 0)
    return -1;
  filedup(f);
  return fd;
}

uint64
sys_read(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return fileread(f, p, n);
}

uint64
sys_write(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;

  return filewrite(f, p, n);
}

uint64
sys_close(void)
{
  int fd;
  struct file *f;

  if (argfd(0, &fd, &f) < 0)
    return -1;
  myproc()->ofile[fd] = 0;
  fileclose(f);
  return 0;
}

uint64
sys_fstat(void)
{
  struct file *f;
  uint64 st; // user pointer to struct stat

  argaddr(1, &st);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return filestat(f, st);
}

// Create the path new as a link to the same inode as old.
uint64
sys_link(void)
{
  char name[DIRSIZ], new[MAXPATH], old[MAXPATH];
  struct inode *dp, *ip;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((ip = namei(old)) == 0) {
    end_op();
    return -1;
  }

  ilock(ip);
  if (ip->type == T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->nlink >= NLINK_MAX) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  ip->nlink++;
  iupdate(ip);
  iunlock(ip);

  if ((dp = nameiparent(new, name)) == 0)
    goto bad;
  ilock(dp);
  // dp may have been unlinked while we resolved it; linking into an
  // orphaned directory leaks ip (itrunc discards the record without
  // dropping ip->nlink).  create() has the same guard.
  if (dp->nlink == 0) {
    iunlockput(dp);
    goto bad;
  }
  if (dp->dev != ip->dev || dirlink(dp, name, ip->inum) < 0) {
    iunlockput(dp);
    goto bad;
  }
  iunlockput(dp);
  iput(ip);

  end_op();

  return 0;

bad:
  ilock(ip);
  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);
  end_op();
  return -1;
}

// Is the directory dp empty except for "." and ".." ?
static int
isdirempty(struct inode *dp)
{
  int off;
  struct dirent de;

  for (off = 2 * sizeof(de); off < dp->size; off += sizeof(de)) {
    if (readi(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("isdirempty: readi");
    if (de.inum != 0)
      return 0;
  }
  return 1;
}

uint64
sys_unlink(void)
{
  struct inode *ip, *dp;
  struct dirent de;
  char name[DIRSIZ], path[MAXPATH];
  uint off;

  if (argstr(0, path, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((dp = nameiparent(path, name)) == 0) {
    end_op();
    return -1;
  }

  ilock(dp);

  // Cannot unlink "." or "..".
  if (namecmp(name, ".") == 0 || namecmp(name, "..") == 0)
    goto bad;

  if ((ip = dirlookup(dp, name, &off)) == 0)
    goto bad;
  ilock(ip);

  if (ip->nlink < 1)
    panic("unlink: nlink < 1");
  if (ip->type == T_DIR && !isdirempty(ip)) {
    iunlockput(ip);
    goto bad;
  }

  memset(&de, 0, sizeof(de));
  if (writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    panic("unlink: writei");
  if (ip->type == T_DIR) {
    dp->nlink--;
    iupdate(dp);
  }
  iunlockput(dp);

  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);

  end_op();

  return 0;

bad:
  iunlockput(dp);
  end_op();
  return -1;
}

static struct inode *
create(char *path, short type, short major, short minor)
{
  struct inode *ip, *dp;
  char name[DIRSIZ];

  if ((dp = nameiparent(path, name)) == 0)
    return 0;

  ilock(dp);

  if (dp->nlink == 0) {
    iunlockput(dp);
    return 0;
  }

  // a new directory's ".." would push dp->nlink past its maximum
  if (type == T_DIR && dp->nlink >= NLINK_MAX) {
    iunlockput(dp);
    return 0;
  }

  if ((ip = dirlookup(dp, name, 0)) != 0) {
    iunlockput(dp);
    ilock(ip);
    if (type == T_FILE && (ip->type == T_FILE || ip->type == T_DEVICE))
      return ip;
    iunlockput(ip);
    return 0;
  }

  if ((ip = ialloc(dp->dev, type)) == 0) {
    iunlockput(dp);
    return 0;
  }

  ilock(ip);
  ip->major = major;
  ip->minor = minor;
  ip->nlink = 1;
  iupdate(ip);

  if (type == T_DIR) { // Create . and .. entries.
    // No ip->nlink++ for ".": avoid cyclic ref count.
    if (dirlink(ip, ".", ip->inum) < 0 || dirlink(ip, "..", dp->inum) < 0)
      goto fail;
  }

  if (dirlink(dp, name, ip->inum) < 0)
    goto fail;

  if (type == T_DIR) {
    // now that success is guaranteed:
    dp->nlink++; // for ".."
    iupdate(dp);
  }

  iunlockput(dp);

  return ip;

fail:
  // something went wrong. de-allocate ip.
  ip->nlink = 0;
  iupdate(ip);
  iunlockput(ip);
  iunlockput(dp);
  return 0;
}

uint64
sys_open(void)
{
  char path[MAXPATH];
  int fd, omode;
  struct file *f;
  struct inode *ip;
  int n;

  argint(1, &omode);
  if ((n = argstr(0, path, MAXPATH)) < 0)
    return -1;

  begin_op();

  if (omode & O_CREATE) {
    ip = create(path, T_FILE, 0, 0);
    if (ip == 0) {
      end_op();
      return -1;
    }
  } else {
    if((ip = namei(path)) == 0){
      end_op();
      return -1;
    }
    ilock(ip);

    int depth = 0;
    while(ip->type == T_SYMLINK && !(omode & O_NOFOLLOW)){
      if(depth++ >= 10){
        iunlockput(ip);
        end_op();
        return -1;
      }
      char target[MAXPATH];
      int n = readi(ip, 0, (uint64)target, 0, sizeof(target) - 1);
      if(n <= 0){
        iunlockput(ip);
        end_op();
        return -1;
      }
      target[n] = '\0';
      iunlockput(ip);
      if((ip = namei(target)) == 0){
        end_op();
        return -1;
      }
      ilock(ip);
    }

    if(ip->type == T_DIR && (omode & ~O_NOFOLLOW) != O_RDONLY){
      iunlockput(ip);
      end_op();
      return -1;
    }
  }

  if (ip->type == T_DEVICE && (ip->major < 0 || ip->major >= NDEV)) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if ((f = filealloc()) == 0 || (fd = fdalloc(f)) < 0) {
    if (f)
      fileclose(f);
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->type == T_DEVICE) {
    f->type = FD_DEVICE;
    f->major = ip->major;
  } else {
    f->type = FD_INODE;
    f->off = 0;
  }
  f->ip = ip;
  f->readable = !(omode & O_WRONLY);
  f->writable = (omode & O_WRONLY) || (omode & O_RDWR);

  if ((omode & O_TRUNC) && ip->type == T_FILE) {
    itrunc(ip);
  }

  iunlock(ip);
  end_op();

  return fd;
}

uint64
sys_mkdir(void)
{
  char path[MAXPATH];
  struct inode *ip;

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = create(path, T_DIR, 0, 0)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_mknod(void)
{
  struct inode *ip;
  char path[MAXPATH];
  int major, minor;

  begin_op();
  argint(1, &major);
  argint(2, &minor);
  if ((argstr(0, path, MAXPATH)) < 0 ||
      (ip = create(path, T_DEVICE, major, minor)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_chdir(void)
{
  char path[MAXPATH];
  struct inode *ip;
  struct proc *p = myproc();

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = namei(path)) == 0) {
    end_op();
    return -1;
  }
  ilock(ip);
  if (ip->type != T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }
  iunlock(ip);
  iput(p->cwd);
  end_op();
  p->cwd = ip;
  return 0;
}

uint64
sys_exec(void)
{
  char path[MAXPATH], *argv[MAXARG];
  int i;
  uint64 uargv, uarg;

  argaddr(1, &uargv);
  if (argstr(0, path, MAXPATH) < 0) {
    return -1;
  }
  memset(argv, 0, sizeof(argv));
  for (i = 0;; i++) {
    if (i >= NELEM(argv)) {
      goto bad;
    }
    if (fetchaddr(uargv + sizeof(uint64) * i, (uint64 *)&uarg) < 0) {
      goto bad;
    }
    if (uarg == 0) {
      argv[i] = 0;
      break;
    }
    argv[i] = kalloc();
    if (argv[i] == 0)
      goto bad;
    if (fetchstr(uarg, argv[i], PGSIZE) < 0)
      goto bad;
  }

  int ret = kexec(path, argv);

  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);

  return ret;

bad:
  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);
  return -1;
}

uint64
sys_pipe(void)
{
  uint64 fdarray; // user pointer to array of two integers
  struct file *rf, *wf;
  int fd0, fd1;
  struct proc *p = myproc();

  argaddr(0, &fdarray);
  if (pipealloc(&rf, &wf) < 0)
    return -1;
  fd0 = -1;
  if ((fd0 = fdalloc(rf)) < 0 || (fd1 = fdalloc(wf)) < 0) {
    if (fd0 >= 0)
      p->ofile[fd0] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  if (copyout(p->pagetable, p->sz, fdarray, (char *)&fd0, sizeof(fd0)) < 0 ||
      copyout(p->pagetable, p->sz, fdarray + sizeof(fd0), (char *)&fd1,
              sizeof(fd1)) < 0) {
    p->ofile[fd0] = 0;
    p->ofile[fd1] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  return 0;
}

uint64
sys_symlink(void)
{
  char target[MAXPATH], path[MAXPATH];
  struct inode *ip;

  if(argstr(0, target, MAXPATH) < 0 || argstr(1, path, MAXPATH) < 0)
    return -1;

  begin_op();
  if((ip = create(path, T_SYMLINK, 0, 0)) == 0){
    end_op();
    return -1;
  }

  int len = strlen(target) + 1;
  if(writei(ip, 0, (uint64)target, 0, len) != len){
    iunlockput(ip);
    end_op();
    return -1;
  }

  iunlockput(ip);
  end_op();
  return 0;
}

static void
vma_unmap_range(struct proc *p, struct vma *vma, uint64 start, uint64 len)
{
  uint64 end = PGROUNDUP(start + len);
  for(uint64 va = start; va < end; va += PGSIZE){
    pte_t *pte = walk(p->pagetable, va, 0);
    if(pte == 0 || (*pte & PTE_V) == 0)
      continue;

    if((vma->flags & MAP_SHARED) && (vma->prot & PROT_WRITE) && (*pte & PTE_SWD)){
      uint64 file_off = vma->offset + (va - vma->addr);
      uint64 n = PGSIZE;
      if(va + n > vma->addr + vma->len)
        n = (vma->addr + vma->len) - va;

      begin_op();
      ilock(vma->f->ip);
      if(file_off < vma->f->ip->size){
        if(file_off + n > vma->f->ip->size)
          n = vma->f->ip->size - file_off;
        writei(vma->f->ip, 0, PTE2PA(*pte), file_off, n);
      }
      iunlock(vma->f->ip);
      end_op();
    }
    uvmunmap(p->pagetable, va, 1, 1);
  }
}

void
vma_unmap_all(struct proc *p)
{
  for(int i = 0; i < NVMA; i++){
    if(p->vmas[i].used){
      vma_unmap_range(p, &p->vmas[i], p->vmas[i].addr, p->vmas[i].len);
      fileclose(p->vmas[i].f);
      p->vmas[i].used = 0;
    }
  }
}

int
mmap_handler(uint64 va, uint64 scause)
{
  struct proc *p = myproc();
  if(va >= MAXVA)
    return -1;

  struct vma *vma = 0;
  for(int i = 0; i < NVMA; i++){
    // whole pages belong to the mapping, not just [addr, addr+len)
    if(p->vmas[i].used && va >= p->vmas[i].addr && va < p->vmas[i].addr + PGROUNDUP(p->vmas[i].len)){
      vma = &p->vmas[i];
      break;
    }
  }
  if(vma == 0)
    return -1;

  // RISC-V has no write-only PTEs, so PROT_WRITE implies readable.
  int canread = vma->prot & (PROT_READ | PROT_WRITE);
  if(scause == 13 && !canread)
    return -1;
  if(scause == 15 && !(vma->prot & PROT_WRITE))
    return -1;

  va = PGROUNDDOWN(va);
  pte_t *pte = walk(p->pagetable, va, 0);
  if(pte != 0 && (*pte & PTE_V)){
    // Resident page.  The only legitimate fault is the first store to a
    // clean MAP_SHARED page: make it writable and remember it is dirty.
    if(scause == 15 && (vma->prot & PROT_WRITE) && !(*pte & PTE_W)){
      *pte |= PTE_W | PTE_SWD;
      sfence_vma();
      return 0;
    }
    return -1;
  }

  char *mem = kalloc();
  if(mem == 0)
    return -1;
  memset(mem, 0, PGSIZE);

  uint64 file_off = vma->offset + (va - vma->addr);
  struct inode *ip = vma->f->ip;
  // copyin()/copyout() may call us while this process already holds the
  // inode lock (e.g. write() from a mapping of the very same file).
  int held = holdingsleep(&ip->lock);
  if(!held)
    ilock(ip);
  readi(ip, 0, (uint64)mem, file_off, PGSIZE);
  if(!held)
    iunlock(ip);

  int perm = PTE_U;
  if(canread)               perm |= PTE_R;
  if(vma->prot & PROT_EXEC) perm |= PTE_X;
  if(vma->prot & PROT_WRITE){
    if(!(vma->flags & MAP_SHARED))
      perm |= PTE_W;                 // private: no write-back needed
    else if(scause == 15)
      perm |= PTE_W | PTE_SWD;       // shared + store fault: page is dirty now
    // shared + load fault: map read-only; first store traps and sets PTE_SWD
  }

  if(mappages(p->pagetable, va, PGSIZE, (uint64)mem, perm) != 0){
    kfree(mem);
    return -1;
  }
  return 0;
}

// fork(): the child gets its own copy of every resident MAP_PRIVATE page and
// shares (same physical page, reference counted) every resident MAP_SHARED page.
int
vma_fork_pages(struct proc *p, struct proc *np)
{
  for(int i = 0; i < NVMA; i++){
    struct vma *vma = &p->vmas[i];
    if(!vma->used)
      continue;
    for(uint64 va = vma->addr; va < vma->addr + PGROUNDUP(vma->len); va += PGSIZE){
      pte_t *pte = walk(p->pagetable, va, 0);
      if(pte == 0 || (*pte & PTE_V) == 0)
        continue;
      if(vma->flags & MAP_SHARED){
        kref((void*)PTE2PA(*pte));
        if(mappages(np->pagetable, va, PGSIZE, PTE2PA(*pte), PTE_FLAGS(*pte)) != 0){
          kfree((void*)PTE2PA(*pte));
          goto err;
        }
        continue;
      }
      char *mem = kalloc();
      if(mem == 0)
        goto err;
      memmove(mem, (char*)PTE2PA(*pte), PGSIZE);
      if(mappages(np->pagetable, va, PGSIZE, (uint64)mem, PTE_FLAGS(*pte)) != 0){
        kfree(mem);
        goto err;
      }
    }
  }
  return 0;

err:
  for(int i = 0; i < NVMA; i++)
    if(p->vmas[i].used)
      uvmunmap(np->pagetable, p->vmas[i].addr, PGROUNDUP(p->vmas[i].len) / PGSIZE, 1);
  return -1;
}

uint64
sys_mmap(void)
{
  uint64 addr, len, offset;
  int prot, flags;
  struct file *f;

  argaddr(0, &addr);
  argaddr(1, &len);
  argint(2, &prot);
  argint(3, &flags);
  if(argfd(4, 0, &f) < 0)
    return -1;
  argaddr(5, &offset);

  if(addr != 0 || offset != 0 || len == 0 || len >= TRAPFRAME)
    return -1;   // len >= TRAPFRAME: also stops PGROUNDUP() overflow
  if(f->type != FD_INODE)
    return -1;
  if(flags != MAP_SHARED && flags != MAP_PRIVATE)
    return -1;
  if((prot & PROT_READ) && !f->readable)
    return -1;
  if((prot & PROT_WRITE) && (flags == MAP_SHARED) && !f->writable)
    return -1;

  struct proc *p = myproc();
  struct vma *vma = 0;
  uint64 top = TRAPFRAME;

  for(int i = 0; i < NVMA; i++){
    if(p->vmas[i].used){
      if(p->vmas[i].addr < top)
        top = p->vmas[i].addr;
    } else if(vma == 0){
      vma = &p->vmas[i];
    }
  }
  if(vma == 0)
    return -1;

  uint64 mapped_len = PGROUNDUP(len);
  if(top < mapped_len || (top - mapped_len) < PGROUNDUP(p->sz))
    return -1;

  vma->used = 1;
  vma->addr = top - mapped_len;
  vma->len = len;
  vma->prot = prot;
  vma->flags = flags;
  vma->f = filedup(f);
  vma->offset = offset;

  return vma->addr;
}

uint64
sys_munmap(void)
{
  uint64 addr, len;
  argaddr(0, &addr);
  argaddr(1, &len);

  if(len == 0)
    return 0;
  if((addr % PGSIZE) != 0)
    return -1;

  struct proc *p = myproc();
  struct vma *vma = 0;
  for(int i = 0; i < NVMA; i++){
    if(p->vmas[i].used && addr >= p->vmas[i].addr && addr < p->vmas[i].addr + PGROUNDUP(p->vmas[i].len)){
      vma = &p->vmas[i];
      break;
    }
  }
  if(vma == 0)
    return -1;

  uint64 unmap_len = PGROUNDUP(len);
  uint64 vma_end = vma->addr + PGROUNDUP(vma->len);

  // Only allow unmapping from the start, from the end, or the whole region
  if(addr != vma->addr && addr + unmap_len < vma_end)
    return -1;

  vma_unmap_range(p, vma, addr, len);

  if(addr == vma->addr && addr + unmap_len >= vma_end){
    fileclose(vma->f);
    vma->used = 0;
  } else if(addr == vma->addr){
    vma->addr += unmap_len;
    vma->offset += unmap_len;
    vma->len = (unmap_len >= vma->len) ? 0 : (vma->len - unmap_len);
  } else {
    vma->len = addr - vma->addr;
  }

  return 0;
}