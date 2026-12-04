/* cellPad scripted input over time: PAD_SCRIPT held presses with pressure and
 * PAD_STICK segments, plus the SDL host path's triggers, sticks and buttons.
 * Actual cellPadGetData with a fake clock and a fake SDL controller (as
 * test_pad_file_reports.c); no game, and no physical controller is opened
 * (SDL is never initialised). One case per process: cellPad reads its
 * environment once. */
#include <time.h>
#include <stdint.h>
static uint64_t fake_ms=1000;
static int fixture_clock_gettime(clockid_t id,struct timespec* ts)
{ (void)id;ts->tv_sec=fake_ms/1000;ts->tv_nsec=(fake_ms%1000)*1000000;return 0; }
#define clock_gettime fixture_clock_gettime
#include "../cellPad.c"
#undef clock_gettime
#include <assert.h>
#include <sys/mman.h>

uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo,g_ww_hi;
void ppu_resv_break_store(uint64_t a){(void)a;}
void ps3_ww_report_inline(uint32_t a,uint64_t v,int w){(void)a;(void)v;(void)w;}
int spu_coh_is_reserved(uint32_t a){(void)a;return 0;}
void spu_coh_notify_write(uint32_t a){(void)a;}
void spu_lockline_lock(void){}
void spu_lockline_unlock(void){}
u32 cellGcm_flip_request_count(void){return 0;}

/* The fake controller: buttons as CELL_PAD_CTRL_* bits, axes as SDL values. */
static int device,attached;
static u16 dev_buttons;
static Sint16 dev_axis[SDL_CONTROLLER_AXIS_MAX];
void SDL_GameControllerUpdate(void){}
SDL_bool SDL_IsGameController(int n){(void)n;return SDL_FALSE;}
SDL_bool SDL_GameControllerGetAttached(SDL_GameController* gc)
{return gc==(SDL_GameController*)&device && attached;}
void SDL_GameControllerClose(SDL_GameController* gc){(void)gc;}
int SDL_GameControllerRumble(SDL_GameController* gc,Uint16 lo,Uint16 hi,Uint32 ms)
{(void)gc;(void)lo;(void)hi;(void)ms;return 0;}
Uint8 SDL_GameControllerGetButton(SDL_GameController* gc,SDL_GameControllerButton b)
{
    (void)gc;
    switch(b){
    case SDL_CONTROLLER_BUTTON_A:return !!(dev_buttons&CELL_PAD_CTRL_CROSS);
    case SDL_CONTROLLER_BUTTON_B:return !!(dev_buttons&CELL_PAD_CTRL_CIRCLE);
    case SDL_CONTROLLER_BUTTON_X:return !!(dev_buttons&CELL_PAD_CTRL_SQUARE);
    case SDL_CONTROLLER_BUTTON_Y:return !!(dev_buttons&CELL_PAD_CTRL_TRIANGLE);
    case SDL_CONTROLLER_BUTTON_START:return !!(dev_buttons&CELL_PAD_CTRL_START);
    case SDL_CONTROLLER_BUTTON_BACK:return !!(dev_buttons&CELL_PAD_CTRL_SELECT);
    default:return 0;
    }
}
Sint16 SDL_GameControllerGetAxis(SDL_GameController* gc,SDL_GameControllerAxis a)
{(void)gc;return a>=0&&a<SDL_CONTROLLER_AXIS_MAX?dev_axis[a]:0;}

static CellPadData* guest=(CellPadData*)(uintptr_t)0x100;
static void read_pad(void){assert(cellPadGetData(0,guest)==CELL_OK);}
static u16 word(unsigned n){return vm_read16(0x104+n*2);}
static u16 buttons(void)
{return word(CELL_PAD_BTN_OFFSET_DIGITAL1)|(word(CELL_PAD_BTN_OFFSET_DIGITAL2)<<8);}
/* Read the pad at `sec` seconds after the first poll (made at fake_ms 1000). */
static void at(double sec){fake_ms=1000+(uint64_t)(sec*1000.0+0.5);read_pad();}
static u16 lx(void){return word(CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X);}
static u16 ly(void){return word(CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y);}
static u16 rx(void){return word(CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X);}
static u16 ry(void){return word(CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y);}

int main(int argc,char** argv)
{
    assert(argc==2);const char* c=argv[1];
    vm_base=mmap(NULL,0x10000,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
    assert(vm_base!=MAP_FAILED);ppu_vm_size=0x10000;
    s_pad_initialized=1;s_max_connect=7;
    for(int i=0;i<PAD_MAX_HOST_PORTS;i++)pad_host_release(&s_host_state[i]);
    s_port_setting[0]=CELL_PAD_SETTING_PRESS_ON;
    if(!strcmp(c,"held_press_lasts_its_duration")){
        setenv("PAD_SCRIPT","2+3:0x4000",1);
        at(0);assert(!buttons());
        at(1.9);assert(!buttons());
        at(2.0);assert(buttons()==CELL_PAD_CTRL_CROSS);
        /* far more polls than an old-style press's 40: still held */
        for(int k=0;k<500;k++){at(2.0+k*0.005);assert(buttons()==CELL_PAD_CTRL_CROSS);}
        at(4.99);assert(buttons()==CELL_PAD_CTRL_CROSS);
        assert(word(CELL_PAD_BTN_OFFSET_PRESS_CROSS)==255);
        at(5.0);assert(!buttons());assert(word(CELL_PAD_BTN_OFFSET_PRESS_CROSS)==0);
        at(9.0);assert(!buttons());
    }else if(!strcmp(c,"overlapping_holds_or_and_take_max_pressure")){
        setenv("PAD_SCRIPT","1+4:0x4000@100,2+4:0x6000@200,3+1:0x0200@60,3+1:0x0200@40",1);
        at(0);at(0.5);assert(!buttons());
        at(1.5);assert(buttons()==CELL_PAD_CTRL_CROSS);
        assert(word(CELL_PAD_BTN_OFFSET_PRESS_CROSS)==100);
        assert(word(CELL_PAD_BTN_OFFSET_PRESS_CIRCLE)==0);
        at(2.5);assert(buttons()==(CELL_PAD_CTRL_CROSS|CELL_PAD_CTRL_CIRCLE));
        assert(word(CELL_PAD_BTN_OFFSET_PRESS_CROSS)==200);
        assert(word(CELL_PAD_BTN_OFFSET_PRESS_CIRCLE)==200);
        at(3.5);assert(buttons()==(CELL_PAD_CTRL_CROSS|CELL_PAD_CTRL_CIRCLE|CELL_PAD_CTRL_R2));
        assert(word(CELL_PAD_BTN_OFFSET_PRESS_R2)==60);
        assert(word(CELL_PAD_BTN_OFFSET_PRESS_L2)==0);
        at(4.5);assert(!(buttons()&CELL_PAD_CTRL_R2) && word(CELL_PAD_BTN_OFFSET_PRESS_R2)==0);
        at(5.5);assert(buttons()==(CELL_PAD_CTRL_CROSS|CELL_PAD_CTRL_CIRCLE));
        assert(word(CELL_PAD_BTN_OFFSET_PRESS_CROSS)==200);
        at(6.0);assert(!buttons());
        assert(word(CELL_PAD_BTN_OFFSET_PRESS_CROSS)==0 && word(CELL_PAD_BTN_OFFSET_PRESS_CIRCLE)==0);
    }else if(!strcmp(c,"stick_segments_return_to_centre_between")){
        setenv("PAD_STICK","128,0,128,128,1,2;255,128,30,200,3,4",1);
        at(0);at(0.5);assert(lx()==128&&ly()==128&&rx()==128&&ry()==128);
        at(1.5);assert(lx()==128&&ly()==0&&rx()==128&&ry()==128);
        at(2.5);assert(lx()==128&&ly()==128&&rx()==128&&ry()==128);
        at(3.5);assert(lx()==255&&ly()==128&&rx()==30&&ry()==200);
        at(4.0);assert(lx()==128&&ly()==128&&rx()==128&&ry()==128);
        at(9.0);assert(lx()==128&&ly()==128&&rx()==128&&ry()==128);
    }else if(!strcmp(c,"single_old_style_press_unchanged")){
        setenv("PAD_SCRIPT","1:0x4000",1);
        setenv("PAD_STICK","140,150,160,170",1);
        at(0);at(0.5);assert(!buttons());assert(lx()==140&&ly()==150&&rx()==160&&ry()==170);
        /* fires on the first poll at or after 1 s and is held for 40 polls,
         * however long they take */
        for(int k=0;k<40;k++){at(1.0+k*0.5);assert(buttons()==CELL_PAD_CTRL_CROSS);
                              assert(word(CELL_PAD_BTN_OFFSET_PRESS_CROSS)==255);}
        at(30.0);assert(!buttons());
        assert(lx()==140&&ly()==150&&rx()==160&&ry()==170);
    }else if(!strcmp(c,"host_trigger_sets_r2_bit_and_pressure")){
        s_sdl_controllers[0]=(SDL_GameController*)&device;attached=1;
        dev_axis[SDL_CONTROLLER_AXIS_TRIGGERRIGHT]=16384;   /* half way */
        dev_axis[SDL_CONTROLLER_AXIS_TRIGGERLEFT]=32767;    /* full */
        dev_axis[SDL_CONTROLLER_AXIS_LEFTX]=-32768;         /* full left */
        dev_axis[SDL_CONTROLLER_AXIS_LEFTY]=32767;          /* full down */
        dev_axis[SDL_CONTROLLER_AXIS_RIGHTX]=32767;
        dev_axis[SDL_CONTROLLER_AXIS_RIGHTY]=-32768;        /* full up */
        dev_buttons=CELL_PAD_CTRL_CROSS|CELL_PAD_CTRL_START|CELL_PAD_CTRL_SELECT;
        at(0);at(0.1);
        assert(buttons()==(CELL_PAD_CTRL_CROSS|CELL_PAD_CTRL_START|CELL_PAD_CTRL_SELECT|
                           CELL_PAD_CTRL_L2|CELL_PAD_CTRL_R2));
        /* the trigger's travel, not full pressure because its bit is set */
        u16 r2=word(CELL_PAD_BTN_OFFSET_PRESS_R2);
        assert(r2>=126&&r2<=128);
        assert(word(CELL_PAD_BTN_OFFSET_PRESS_L2)==255);
        assert(word(CELL_PAD_BTN_OFFSET_PRESS_CROSS)==255);
        assert(word(CELL_PAD_BTN_OFFSET_PRESS_CIRCLE)==0);
        assert(lx()==0&&ly()==255&&rx()==255&&ry()==0);
        /* a light touch below the digital threshold: pressure, no bit */
        dev_axis[SDL_CONTROLLER_AXIS_TRIGGERRIGHT]=2000;dev_buttons=0;
        at(0.2);assert(!(buttons()&CELL_PAD_CTRL_R2));
        assert(word(CELL_PAD_BTN_OFFSET_PRESS_R2)>0&&word(CELL_PAD_BTN_OFFSET_PRESS_R2)<20);
        assert(!(buttons()&(CELL_PAD_CTRL_CROSS|CELL_PAD_CTRL_START|CELL_PAD_CTRL_SELECT)));
    }else if(!strcmp(c,"pad_no_host_ignores_host_trigger")){
        setenv("PAD_NO_HOST","1",1);
        s_sdl_controllers[0]=(SDL_GameController*)&device;attached=1;
        dev_axis[SDL_CONTROLLER_AXIS_TRIGGERRIGHT]=32767;
        dev_axis[SDL_CONTROLLER_AXIS_LEFTX]=-32768;
        dev_buttons=CELL_PAD_CTRL_CROSS;
        at(0.1);at(0.2);
        assert(!buttons());
        assert(word(CELL_PAD_BTN_OFFSET_PRESS_R2)==0&&word(CELL_PAD_BTN_OFFSET_PRESS_CROSS)==0);
        assert(lx()==128);
    }else{fprintf(stderr,"unknown case %s\n",c);return 2;}
    printf("PASS %s\n",c);
    return 0;
}
