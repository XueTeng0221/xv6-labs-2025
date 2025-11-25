#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "fcntl.h"
#include "fs.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "file.h"
#include "proc.h"
#include "defs.h"

struct spinlock tickslock;
uint ticks;

extern char trampoline[], uservec[];

// in kernelvec.S, calls kerneltrap().
void kernelvec();

extern int devintr();

void
trapinit(void)
{
  initlock(&tickslock, "time");
}

// set up to take exceptions and traps while in the kernel.
void
trapinithart(void)
{
  w_stvec((uint64)kernelvec);
}

//
// handle an interrupt, exception, or system call from user space.
// called from, and returns to, trampoline.S
// return value is user satp for trampoline.S to switch to.
//
uint64
usertrap(void)
{
  int which_dev = 0;

  if((r_sstatus() & SSTATUS_SPP) != 0)
    panic("usertrap: not from user mode");

  // send interrupts and exceptions to kerneltrap(),
  // since we're now in the kernel.
  w_stvec((uint64)kernelvec);  //DOC: kernelvec

  struct proc *p = myproc();
  
  // save user program counter.
  p->trapframe->epc = r_sepc();
  
  if(r_scause() == 8){
    // system call

    if(killed(p))
      kexit(-1);

    // sepc points to the ecall instruction,
    // but we want to return to the next instruction.
    p->trapframe->epc += 4;

    // an interrupt will change sepc, scause, and sstatus,
    // so enable only now that we're done with those registers.
    intr_on();

    syscall();
  } else if((which_dev = devintr()) != 0){
    // ok
  } else if(r_scause() == 13 || r_scause() == 15) {
    // 页错误：load (13) 或 store (15)
    uint64 va = r_stval();  // 获取错误地址

    struct proc *p = myproc();
    struct vma *v = 0;
    int is_vma_fault = 0;

    // 1. 检查 fault 地址是否在某个 VMA 范围内
    // 且 VA 不能超过 MAXVA，也不能触碰 Guard Page (通常 stack 下方)
    if(va < MAXVA && va >= 0) {
      for(int i = 0; i < NVMA; i++){
        if(p->vmas[i].valid && va >= p->vmas[i].addr && va < (p->vmas[i].addr + p->vmas[i].length)){
          v = &p->vmas[i];
          is_vma_fault = 1;
          break;
        }
      }
    }

    if(is_vma_fault){
      // 2. 分配物理页
      uint64 va_start = PGROUNDDOWN(va);
      pte_t *pte = walk(p->pagetable, va_start, 0);

      // **关键修改**：检查页面是否已经存在
      if(pte && (*pte & PTE_V)){
        // 页面已经存在，这是一个权限错误
        // 例如：写入只读页面（PROT_READ，但尝试写入）
        if(r_scause() == 15 && !(v->prot & PROT_WRITE)){
          // Store Page Fault 到只读页面 -> 杀死进程
          printf("usertrap(): write to read-only mmap region, pid=%d\n", p->pid);
          setkilled(p);
        } else {
          // 其他权限问题
          printf("usertrap(): permission fault in mmap region, pid=%d\n", p->pid);
          setkilled(p);
        }
      } else {
        // 页面不存在，执行惰性加载
        char *mem = kalloc();
        if(mem == 0){
          p->killed = 1;
        } else {
          memset(mem, 0, PGSIZE);

          // 从文件读取内容
          int offset = v->offset + (va_start - v->addr);

          begin_op();
          ilock(v->file->ip);
          readi(v->file->ip, 0, (uint64)mem, offset, PGSIZE);
          iunlock(v->file->ip);
          end_op();

          // 设置权限
          int perm = PTE_U;
          if(v->prot & PROT_READ) perm |= PTE_R;
          if(v->prot & PROT_WRITE) perm |= PTE_W;
          // 注意：不设置 PTE_X（可执行权限）

          // 映射到页表
          if(mappages(p->pagetable, va_start, PGSIZE, (uint64)mem, perm) != 0){
            kfree(mem);
            p->killed = 1;
          }
        }
      }
    } else {
      // 3. 不是 VMA 区域，尝试处理普通的懒分配（sbrk lazy allocation）
      if(vmfault(p->pagetable, va, r_scause() == 13) == 0) {
        // vmfault 返回 0 表示失败（非法访问或 OOM）
        printf("usertrap(): unexpected scause %lx pid=%d\n", r_scause(), p->pid);
        printf("            sepc=%lx stval=%lx\n", r_sepc(), r_stval());
        setkilled(p);
      }
    }
  } else {
    printf("usertrap(): unexpected scause 0x%lx pid=%d\n", r_scause(), p->pid);
    printf("            sepc=0x%lx stval=0x%lx\n", r_sepc(), r_stval());
    setkilled(p);
  }

  if(killed(p))
    kexit(-1);

  // give up the CPU if this is a timer interrupt.
  if(which_dev == 2)
    yield();

  prepare_return();

  // the user page table to switch to, for trampoline.S
  uint64 satp = MAKE_SATP(p->pagetable);

  // return to trampoline.S; satp value in a0.
  return satp;
}

//
// set up trapframe and control registers for a return to user space
//
void
prepare_return(void)
{
  struct proc *p = myproc();

  // we're about to switch the destination of traps from
  // kerneltrap() to usertrap(). because a trap from kernel
  // code to usertrap would be a disaster, turn off interrupts.
  intr_off();

  // send syscalls, interrupts, and exceptions to uservec in trampoline.S
  uint64 trampoline_uservec = TRAMPOLINE + (uservec - trampoline);
  w_stvec(trampoline_uservec);

  // set up trapframe values that uservec will need when
  // the process next traps into the kernel.
  p->trapframe->kernel_satp = r_satp();         // kernel page table
  p->trapframe->kernel_sp = p->kstack + PGSIZE; // process's kernel stack
  p->trapframe->kernel_trap = (uint64)usertrap;
  p->trapframe->kernel_hartid = r_tp();         // hartid for cpuid()

  // set up the registers that trampoline.S's sret will use
  // to get to user space.
  
  // set S Previous Privilege mode to User.
  unsigned long x = r_sstatus();
  x &= ~SSTATUS_SPP; // clear SPP to 0 for user mode
  x |= SSTATUS_SPIE; // enable interrupts in user mode
  w_sstatus(x);

  // set S Exception Program Counter to the saved user pc.
  w_sepc(p->trapframe->epc);
}

// interrupts and exceptions from kernel code go here via kernelvec,
// on whatever the current kernel stack is.
void 
kerneltrap()
{
  int which_dev = 0;
  uint64 sepc = r_sepc();
  uint64 sstatus = r_sstatus();
  uint64 scause = r_scause();
  
  if((sstatus & SSTATUS_SPP) == 0)
    panic("kerneltrap: not from supervisor mode");
  if(intr_get() != 0)
    panic("kerneltrap: interrupts enabled");

  if((which_dev = devintr()) == 0){
    // interrupt or trap from an unknown source
    printf("scause=0x%lx sepc=0x%lx stval=0x%lx\n", scause, r_sepc(), r_stval());
    panic("kerneltrap");
  }

  // give up the CPU if this is a timer interrupt.
  if(which_dev == 2 && myproc() != 0)
    yield();

  // the yield() may have caused some traps to occur,
  // so restore trap registers for use by kernelvec.S's sepc instruction.
  w_sepc(sepc);
  w_sstatus(sstatus);
}

void
clockintr()
{
  if(cpuid() == 0){
    acquire(&tickslock);
    ticks++;
    wakeup(&ticks);
    release(&tickslock);
  }

  // ask for the next timer interrupt. this also clears
  // the interrupt request. 1000000 is about a tenth
  // of a second.
  w_stimecmp(r_time() + 1000000);
}

// check if it's an external interrupt or software interrupt,
// and handle it.
// returns 2 if timer interrupt,
// 1 if other device,
// 0 if not recognized.
int
devintr()
{
  uint64 scause = r_scause();

  if(scause == 0x8000000000000009L){
    // this is a supervisor external interrupt, via PLIC.

    // irq indicates which device interrupted.
    int irq = plic_claim();

    if(irq == UART0_IRQ){
      uartintr();
    } else if(irq == VIRTIO0_IRQ){
      virtio_disk_intr();
    } else if(irq){
      printf("unexpected interrupt irq=%d\n", irq);
    }

    // the PLIC allows each device to raise at most one
    // interrupt at a time; tell the PLIC the device is
    // now allowed to interrupt again.
    if(irq)
      plic_complete(irq);

    return 1;
  } else if(scause == 0x8000000000000005L){
    // timer interrupt.
    clockintr();
    return 2;
  } else {
    return 0;
  }
}

