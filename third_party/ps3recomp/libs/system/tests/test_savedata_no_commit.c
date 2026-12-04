/*
 * cellSaveData's file operations must not make guest pages accessible behind
 * the title's back. The funcFile path used to commit the whole fileBufSize
 * (16 MB for some titles) before the operation; inside an area with lv2
 * page-fault notification that left pages readable with nothing mapped, the
 * title's pager was never told, and data it placed there later read as zeros.
 *
 * Here a guest window is inaccessible and a fault handler stands in for the
 * pager (it maps the faulting 64 KB page and records it). A READ of 100 bytes
 * into a 16 MB buffer and a WRITE of 70,000 bytes must touch only the pages of
 * the bytes they move; dispatch_func_file must touch none.
 *
 * Built and run by tools/test_savedata_no_commit.py, which passes a scratch
 * directory (the save root) as argv[1] and removes it afterwards.
 */
#include "../cellSaveData.c"
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*)) { (void)nid; (void)name; (void)fn; }
ps3_guest_caller_fn g_ps3_guest_caller;

#define VM_SIZE   0x3000000u
#define WIN_LO    0x1000000u    /* the "paged" window: inaccessible until faulted */
#define WIN_HI    0x3000000u
#define PAGE      0x10000u
static int s_faults[(WIN_HI - WIN_LO) / PAGE];

static void on_fault(int sig, siginfo_t* si, void* uc)
{
    (void)uc;
    uintptr_t a = (uintptr_t)si->si_addr;
    if (a >= (uintptr_t)vm_base + WIN_LO && a < (uintptr_t)vm_base + WIN_HI) {
        uint32_t ea = (uint32_t)(a - (uintptr_t)vm_base) & ~(PAGE - 1u);
        mprotect(vm_base + ea, PAGE, PROT_READ | PROT_WRITE);   /* the pager maps it */
        s_faults[(ea - WIN_LO) / PAGE]++;
        return;
    }
    signal(sig, SIG_DFL);
}

/* Accessible to the host? A write(2) from the page fails with EFAULT if not. */
static int accessible(uint32_t ea)
{
    int fd[2]; char b[8];
    if (pipe(fd)) return -1;
    ssize_t w = write(fd[1], vm_base + ea, 8);
    if (w == 8) { ssize_t r = read(fd[0], b, 8); (void)r; }
    close(fd[0]); close(fd[1]);
    return w == 8;
}

static int s_failed;
static void check(int ok, const char* what)
{
    printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) s_failed++;
}

static int faulted_pages(void)
{
    int n = 0;
    for (unsigned i = 0; i < sizeof s_faults / sizeof *s_faults; i++) n += s_faults[i] != 0;
    return n;
}

#define FILE_OPD 0x900u
static u32 s_op, s_size, s_bufsize, s_buf;
static void guest_callback(u32 opd, u64 cb, u64 get, u64 set,
                           u64 a, u64 b, u64 c, u64 d, u64 e)
{
    (void)opd; (void)get; (void)a; (void)b; (void)c; (void)d; (void)e;
    vm_write32((u32)set + 0, s_op);
    vm_write32((u32)set + 8, CELL_SAVEDATA_FILETYPE_NORMALFILE);
    vm_write32((u32)set + 28, 0x300);          /* fileName */
    vm_write32((u32)set + 32, 0);              /* fileOffset */
    vm_write32((u32)set + 36, s_size);
    vm_write32((u32)set + 40, s_bufsize);
    vm_write32((u32)set + 44, s_buf);
    vm_write32((u32)cb, CELL_SAVEDATA_CBRESULT_OK_NEXT);
}

int main(int argc, char** argv)
{
    if (argc < 2) { puts("FAIL: usage: test_savedata_no_commit SCRATCH_DIR"); return 1; }
    vm_base = mmap(NULL, VM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (vm_base == MAP_FAILED) { puts("FAIL: mmap"); return 1; }
    mprotect(vm_base + WIN_LO, WIN_HI - WIN_LO, PROT_NONE);
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL);
    if (cellSaveData_set_scratch_region(0x100000, 0x20000) != CELL_OK) { puts("FAIL: scratch region"); return 1; }
    strcpy((char*)vm_base + 0x300, "DATA.BIN");
    g_ps3_guest_caller = guest_callback;

    /* A save folder holding a 100-byte file. */
    char path[1200];
    snprintf(path, sizeof path, "%s/DATA.BIN", argv[1]);
    FILE* f = fopen(path, "wb");
    if (!f) { puts("FAIL: cannot create the save file"); return 1; }
    for (int i = 0; i < 100; i++) fputc(0x40 + i, f);
    fclose(f);

    /* READ 100 bytes into a 16 MB buffer at the start of the window. */
    uint32_t ud = 0;
    CellSaveDataFileSet set;
    s_op = CELL_SAVEDATA_FILEOP_READ; s_size = 100; s_bufsize = 0x1000000; s_buf = WIN_LO;
    s32 cb = dispatch_func_file(FILE_OPD, &ud, 0, &set);
    check(cb == CELL_SAVEDATA_CBRESULT_OK_NEXT, "funcFile asks for a read");
    check(faulted_pages() == 0 && accessible(WIN_LO) == 0 && accessible(WIN_LO + 0x800000) == 0,
          "dispatch_func_file leaves the 16 MB buffer's pages untouched (nothing committed)");
    s32 got = process_file_op(argv[1], &set);
    int same = 1;
    for (int i = 0; i < 100; i++) same &= vm_base[WIN_LO + i] == (uint8_t)(0x40 + i);
    check(got == 100 && same, "the read delivers the file's 100 bytes");
    check(s_faults[0] == 1 && faulted_pages() == 1,
          "the read faults in the one page it writes, as a guest access would");
    check(accessible(WIN_LO + PAGE) == 0 && accessible(WIN_LO + 0xFF0000) == 0,
          "the rest of the 16 MB buffer stays inaccessible");

    /* WRITE 70,000 bytes (two pages) from a buffer the title has filled. */
    const uint32_t wb = WIN_LO + 0x1000000;
    for (uint32_t i = 0; i < 70000; i++) vm_base[wb + i] = (uint8_t)(i * 7u);   /* faults 2 pages */
    memset(s_faults, 0, sizeof s_faults);
    s_op = CELL_SAVEDATA_FILEOP_WRITE; s_size = 70000; s_bufsize = 0x1000000; s_buf = wb;
    cb = dispatch_func_file(FILE_OPD, &ud, 0, &set);
    s32 wrote = process_file_op(argv[1], &set);
    check(wrote == 70000, "the write reports 70,000 bytes");
    f = fopen(path, "rb");
    int ok = f != NULL;
    for (uint32_t i = 0; ok && i < 70000; i++) ok = fgetc(f) == (int)(uint8_t)(i * 7u);
    if (f) { ok = ok && fgetc(f) == EOF; fclose(f); }
    check(ok, "the file holds exactly the buffer's 70,000 bytes");
    check(faulted_pages() == 0 && accessible(wb + 2 * PAGE) == 0,
          "the write commits nothing past the bytes it reads");
    remove(path);

    munmap(vm_base, VM_SIZE);
    if (s_failed) { printf("FAIL (%d failed)\n", s_failed); return 1; }
    puts("PASS (0 failed)");
    return 0;
}
