/* cellGameBootCheck reports the game type from the PARAM.SFO CATEGORY: "HG" (a PSN download that boots from
 * /dev_hdd0/game/<id>) is an HDD game, "DG" a disc game, and a title without a CATEGORY keeps the default (disc).
 * A title that checks the type and does not get the one it expects gives up at boot.
 *
 * clang -std=gnu17 -I include libs/system/tests/test_game_category.c
 * -Wl,-dead_strip -o /tmp/test_game_category && /tmp/test_game_category */
#include "../cellGame.c"
#include <assert.h>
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

ps3_guest_caller_fn g_ps3_guest_caller;
const char* ppu_vfs_root;   /* the loader's; cellGame_set_content_path overrides it */

static void put16(unsigned char* p, unsigned v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); }
static void put32(unsigned char* p, unsigned v) { put16(p, v & 0xFFFF); put16(p + 2, v >> 16); }

/* A PARAM.SFO of the given string entries (key, value), in the layout sfo_read_string reads. */
static void write_sfo(const char* path, const char* const (*kv)[2], int n)
{
    unsigned char hdr[0x14 + 8 * 0x10] = { 0 };
    unsigned char keys[256], data[256];
    unsigned ko = 0, dof = 0;
    memcpy(hdr, "\0PSF", 4);
    put32(hdr + 4, 0x101);
    put32(hdr + 0x10, (unsigned)n);
    for (int i = 0; i < n; i++) {
        unsigned kl = (unsigned)strlen(kv[i][0]) + 1, vl = (unsigned)strlen(kv[i][1]) + 1;
        unsigned char* e = hdr + 0x14 + i * 0x10;
        put16(e + 0, ko); put16(e + 2, 0x0204); put32(e + 4, vl); put32(e + 8, vl); put32(e + 12, dof);
        memcpy(keys + ko, kv[i][0], kl); ko += kl;
        memcpy(data + dof, kv[i][1], vl); dof += vl;
    }
    const unsigned key_tab = 0x14 + (unsigned)n * 0x10;
    put32(hdr + 8, key_tab);
    put32(hdr + 0xC, key_tab + ko);
    FILE* f = fopen(path, "wb");
    assert(f);
    fwrite(hdr, 1, key_tab, f); fwrite(keys, 1, ko, f); fwrite(data, 1, dof, f);
    fclose(f);
}

static unsigned boot_type(const char* sfo_path, const char* category)
{
    if (category) {
        const char* const kv[2][2] = { { "TITLE_ID", "TEST00000" }, { "CATEGORY", category } };
        write_sfo(sfo_path, kv, 2);
    } else {
        const char* const kv[1][2] = { { "TITLE_ID", "TEST00000" } };
        write_sfo(sfo_path, kv, 1);
    }
    cellGame_init_from_paramsfo(sfo_path);
    assert(cellGameBootCheck((u32*)0x100, (u32*)0x104, (CellGameContentSize*)0x200, (char*)0x300) == CELL_OK);
    return vm_read32(0x100);
}

/* The attributes the last boot_type() call's BootCheck reported. */
static unsigned boot_attributes(void) { return vm_read32(0x104); }

int main(void)
{
    char root[] = "/tmp/ps3recomp-game-category-XXXXXX";
    assert(mkdtemp(root));
    char sfo[256];
    snprintf(sfo, sizeof sfo, "%s/PARAM.SFO", root);
    vm_base = calloc(1, 65536); assert(vm_base);
    cellGame_set_content_path(root);

    assert(boot_type(sfo, NULL) == CELL_GAME_GAMETYPE_DISC);      /* no CATEGORY: the default */
    assert(boot_type(sfo, "HG") == CELL_GAME_GAMETYPE_HDD);
    assert(boot_type(sfo, "DG") == CELL_GAME_GAMETYPE_DISC);
    assert(boot_type(sfo, "HG") == CELL_GAME_GAMETYPE_HDD);
    assert(boot_type(sfo, "XX") == CELL_GAME_GAMETYPE_HDD);       /* an unmapped CATEGORY changes nothing */
    assert(boot_attributes() == 0);

    /* A disc game's update ("GD"): a disc game with the PATCH attribute, and the update's
     * parameters (TITLE_ID, APP_VER) are the ones the title reads. */
    {
        const char* const kv[3][2] = { { "TITLE_ID", "TEST00001" }, { "CATEGORY", "GD" },
                                       { "APP_VER", "01.22" } };
        write_sfo(sfo, kv, 3);
        cellGame_init_from_paramsfo(sfo);
        assert(cellGameBootCheck((u32*)0x100, (u32*)0x104, (CellGameContentSize*)0x200, (char*)0x300) == CELL_OK);
        assert(vm_read32(0x100) == CELL_GAME_GAMETYPE_DISC);
        assert(boot_attributes() == CELL_GAME_ATTRIBUTE_PATCH);
        char buf[16] = { 0 };
        assert(cellGameGetParamString(CELL_GAME_PARAMID_TITLE_ID, (char*)0x400, 10) == CELL_OK);
        assert(strcmp((const char*)vm_base + 0x400, "TEST00001") == 0);
        assert(cellGameGetParamString(CELL_GAME_PARAMID_APP_VER, (char*)0x420, 6) == CELL_OK);
        memcpy(buf, vm_base + 0x420, 6);
        assert(strcmp(buf, "01.22") == 0);
    }
    assert(boot_type(sfo, "DG") == CELL_GAME_GAMETYPE_DISC);
    assert(boot_attributes() == 0);

    /* Game data that is not there: DataCheck answers RET_NONE, and ContentPermit answers empty
     * paths and creates nothing, here or under the VFS root. Data that is there gets its paths. */
    {
        char vfs[300], probe[400];
        snprintf(vfs, sizeof vfs, "%s/vfs", root);
        assert(mkdir(vfs, 0755) == 0);
        ppu_vfs_root = vfs;
        strcpy((char*)vm_base + 0x500, "MISSING01");
        assert(cellGameDataCheck(CELL_GAME_GAMETYPE_GAMEDATA, (char*)0x500, (CellGameContentSize*)0x200) == CELL_GAME_RET_NONE);
        memset(vm_base + 0x600, 'x', 0x200);
        assert(cellGameContentPermit((char*)0x600, (char*)0x700) == CELL_OK);
        assert(vm_base[0x600] == 0 && vm_base[0x700] == 0);
        struct stat st;
        snprintf(probe, sizeof probe, "%s/MISSING01", root);
        assert(stat(probe, &st) != 0);
        snprintf(probe, sizeof probe, "%s/game", vfs);
        assert(stat(probe, &st) != 0);

        snprintf(probe, sizeof probe, "%s/HAVE00001", root);
        assert(mkdir(probe, 0755) == 0);
        strcpy((char*)vm_base + 0x500, "HAVE00001");
        assert(cellGameDataCheck(CELL_GAME_GAMETYPE_GAMEDATA, (char*)0x500, (CellGameContentSize*)0x200) == CELL_OK);
        assert(cellGameContentPermit((char*)0x600, (char*)0x700) == CELL_OK);
        assert(strcmp((const char*)vm_base + 0x600, "/dev_hdd0/game/HAVE00001") == 0);
        assert(strcmp((const char*)vm_base + 0x700, "/dev_hdd0/game/HAVE00001/USRDIR") == 0);

        /* Missing data the title then creates: CreateGameData makes <content>/<dir>/USRDIR,
         * and the ContentPermit after it reports that data. With no PS3_HDD0_ROOT the
         * runtime's /dev_hdd0 lies under the VFS root, so the folders are made there too. */
        unsetenv("PS3_HDD0_ROOT");
        strcpy((char*)vm_base + 0x500, "MADE00001");
        assert(cellGameDataCheck(CELL_GAME_GAMETYPE_GAMEDATA, (char*)0x500, (CellGameContentSize*)0x200) == CELL_GAME_RET_NONE);
        memset(vm_base + 0x800, 0, 0x100);
        assert(cellGameCreateGameData((CellGameSetInitParams*)0x800, (char*)0x900, (char*)0xA00) == CELL_OK);
        snprintf(probe, sizeof probe, "%s/MADE00001/USRDIR", root);
        assert(stat(probe, &st) == 0 && S_ISDIR(st.st_mode));
        assert(cellGameContentPermit((char*)0x600, (char*)0x700) == CELL_OK);
        assert(strcmp((const char*)vm_base + 0x600, "/dev_hdd0/game/MADE00001") == 0);
        assert(strcmp((const char*)vm_base + 0x700, "/dev_hdd0/game/MADE00001/USRDIR") == 0);
        snprintf(probe, sizeof probe, "%s/game/MADE00001/USRDIR", vfs);
        assert(stat(probe, &st) == 0);

        /* With PS3_HDD0_ROOT set (the port's case) the content root already is /dev_hdd0, and
         * nothing is made under the VFS root (the disc layer). */
        setenv("PS3_HDD0_ROOT", root, 1);
        strcpy((char*)vm_base + 0x500, "MADE00002");
        assert(cellGameDataCheck(CELL_GAME_GAMETYPE_GAMEDATA, (char*)0x500, (CellGameContentSize*)0x200) == CELL_GAME_RET_NONE);
        assert(cellGameCreateGameData((CellGameSetInitParams*)0x800, (char*)0x900, (char*)0xA00) == CELL_OK);
        assert(cellGameContentPermit((char*)0x600, (char*)0x700) == CELL_OK);
        assert(strcmp((const char*)vm_base + 0x700, "/dev_hdd0/game/MADE00002/USRDIR") == 0);
        snprintf(probe, sizeof probe, "%s/MADE00002/USRDIR", root);
        assert(stat(probe, &st) == 0);
        snprintf(probe, sizeof probe, "%s/game/MADE00002", vfs);
        assert(stat(probe, &st) != 0);
        unsetenv("PS3_HDD0_ROOT");

        char cmd[600];
        snprintf(cmd, sizeof cmd, "rm -rf '%s/HAVE00001' '%s/MADE00001' '%s/MADE00002' '%s'",
                 root, root, root, vfs);
        assert(system(cmd) == 0);
    }

    assert(unlink(sfo) == 0); assert(rmdir(root) == 0);
    free(vm_base);
    puts("cellGameBootCheck reports the game type and PATCH attribute from PARAM.SFO CATEGORY");
}
