/* SwitchRecomp - Copyright 2026 MZ Labs
   Licensed under the GNU Affero General Public License v3.0, see LICENSE.txt and NOTICE.txt.
   Forks and derived works have to keep the credit to SwitchRecomp by MZ Labs and the startup screen. */
/* SDL2 backend: window, GL context, keyboard and game controllers. this is the macOS backend (there is no
   GLX or WGL there) and it also works anywhere SDL2 does. the window and its GL context are made on the main
   thread in video_init (Cocoa wants that), the GPU thread only makes the context current. macOS tops out at
   OpenGL 4.1 core, so the context tries 4.6 down to 4.3 and lands on 4.1 there; shader compile threads need
   shared contexts, which SDL2 cannot give us, so they stay off and shaders compile on the GPU thread.
   F1 help F3 screenshot F4 fps limit F5 trace F8 full res screenshot F11/Alt+Enter fullscreen Esc quit */
#include "rt.h"
#include <SDL.h>
#include <time.h>

static SDL_Window* g_win; static SDL_GLContext g_ctx;
static volatile int g_ww=1280, g_wh=720; static int g_fullscreen=0, g_want_fs=1;
static int g_seconds=0, g_maxframes=-1; static char g_shot[1024]; static u64 g_start; static u64 g_press=0, g_press_at=0, g_press_len=300;
static char g_script[8192]; static char g_title[256]; static volatile int g_shot_req;
extern int g_opt_fps;

/* extra ini remaps, for games whose PC controls differ from the generic map below (ReMeat ships
   arrows_stick=1 and keymap=LShift:9 so Meat Boy's arrows move him and left shift is his run/R-button):
   arrows_stick=1 also drives the left stick from the arrow keys (menus keep the d-pad bits),
   keymap=Name:bit,Name:bit... adds a key on a HidNpadButton bit (8=ZL, 9=ZR, 0=A, 1=B, 2=X, 3=Y),
   keys=Name:bit,... is a full override: a bit listed there loses its default keys and only the listed
   ones count (None:bit unbinds it). Names are SDL scancode names ("Space", "LShift", "A", "Return", ...) */
static int g_arrows_stick;
static int g_pause_sc=SDL_SCANCODE_ESCAPE; static int g_last_key, g_last_key_seq, g_mouse_x, g_mouse_y, g_mouse_seq;
static struct { int sc, bit; } g_remap[16]; static int g_nremap;
static struct { int sc, bit; } g_bind[24]; static int g_nbind; static u64 g_bind_mask; /* sc=-1: None:<bit> */
static int scan_by_name(const char* n){
  static const struct { const char* n; int sc; } t[]={
    {"LShift",SDL_SCANCODE_LSHIFT},{"RShift",SDL_SCANCODE_RSHIFT},{"LCtrl",SDL_SCANCODE_LCTRL},{"RCtrl",SDL_SCANCODE_RCTRL},
    {"LAlt",SDL_SCANCODE_LALT},{"RAlt",SDL_SCANCODE_RALT},{"Space",SDL_SCANCODE_SPACE},{"Return",SDL_SCANCODE_RETURN},
    {"Tab",SDL_SCANCODE_TAB},{"CapsLock",SDL_SCANCODE_CAPSLOCK},{"Up",SDL_SCANCODE_UP},{"Down",SDL_SCANCODE_DOWN},
    {"Left",SDL_SCANCODE_LEFT},{"Right",SDL_SCANCODE_RIGHT},{NULL,0}};
  for(int i=0;t[i].n;i++) if(!strcasecmp(n,t[i].n)) return t[i].sc;
  { int sc=SDL_GetScancodeFromName(n); if(sc>0) return sc; }
  return -1; }

void backend_ini(const char* k, const char* v){
  if(!strcmp(k,"arrows_stick")) g_arrows_stick=atoi(v);
  else if(!strcmp(k,"keys")){ g_nbind=0; g_bind_mask=0; const char* p=v;
    while(*p && g_nbind<24){ char nm[32]; int i=0; while(*p && *p!=':' && *p!=',' && i<31) nm[i++]=*p++; nm[i]=0;
      if(*p!=':') break; p++; int bit=atoi(p); while(*p && *p!=',') p++; if(*p==',') p++;
      if(bit<0 || bit>15) continue;
      int sc= !strcasecmp(nm,"None")? -1 : scan_by_name(nm);
      if(sc==-1 && strcasecmp(nm,"None")) continue;
      g_bind[g_nbind].sc=sc; g_bind[g_nbind].bit=bit; g_nbind++; g_bind_mask|=1ull<<bit; }
    if(g_nbind) LOG("controls: keyboard override from keys= (%d bindings)\n",g_nbind); }
  else if(!strcmp(k,"keymap")){ g_nremap=0; const char* p=v;
    while(*p && g_nremap<16){ char nm[32]; int i=0; while(*p && *p!=':' && *p!=',' && i<31) nm[i++]=*p++; nm[i]=0;
      if(*p!=':') break; p++; int bit=atoi(p); while(*p && *p!=',') p++; if(*p==',') p++;
      int sc=scan_by_name(nm); if(sc>=0 && bit>=0 && bit<16){ g_remap[g_nremap].sc=sc; g_remap[g_nremap].bit=bit; g_nremap++; } } }
  else if(!strcmp(k,"pause_key")){ int sc=scan_by_name(v); if(sc>0) g_pause_sc=sc; }
  else if(!strcmp(k,"forced_vsync")){ if(g_ctx) SDL_GL_SetSwapInterval(atoi(v)? 1 : 0); }
  else if(!strcmp(k,"fullscreen")) g_want_fs=atoi(v);
  else if(!strcmp(k,"seconds")) g_seconds=atoi(v);
  else if(!strcmp(k,"frames")) g_maxframes=atoi(v);
  else if(!strcmp(k,"shot")) strncpy(g_shot,v,1023);
  else if(!strcmp(k,"press")) g_press=strtoull(v,NULL,16);
  else if(!strcmp(k,"press_at")) g_press_at=strtoull(v,NULL,10);
  else if(!strcmp(k,"press_len")) g_press_len=strtoull(v,NULL,10);
  else if(!strcmp(k,"script")) strncpy(g_script,v,8191);
  else if(!strcmp(k,"renderer")){ extern int g_edenvk_want; g_edenvk_want= !strcmp(v,"vulkan"); }   /* opengl (default) or vulkan (edenvk.h) */
}

/* renderer=vulkan needs a native surface handle: not on this backend yet */
int backend_vk_window(void** display, void** surface, int* w, int* h){ (void)display; (void)surface; (void)w; (void)h; return 0; }

int video_has_gl(void){ return 1; }

/* ---------------------------------------------------------------- game controllers (SDL2, by position) */
static SDL_GameController* g_pad_gc; static u64 g_pad_scan;

static i32 dz(i32 v){ return (v>-7000 && v<7000)? 0 : v; }

static void pad_poll(u64* b, i32* lx, i32* ly, i32* rx, i32* ry){
  if(g_pad_gc && !SDL_GameControllerGetAttached(g_pad_gc)){ SDL_GameControllerClose(g_pad_gc); g_pad_gc=NULL; LOG("controllers: disconnected\n"); }
  if(!g_pad_gc){ u64 now=plat_ns(); if(now-g_pad_scan<1000000000ull) return; g_pad_scan=now;
    for(int i=0;i<SDL_NumJoysticks() && !g_pad_gc;i++) if(SDL_IsGameController(i)) g_pad_gc=SDL_GameControllerOpen(i);
    if(!g_pad_gc) return;
    LOG("controllers: %s\n",SDL_GameControllerName(g_pad_gc)? SDL_GameControllerName(g_pad_gc) : "connected"); }
  SDL_GameController* g=g_pad_gc;
  /* SDL names buttons by Xbox position: A bottom, B right, X left, Y top */
  static const struct { int sdl, bit; } m[]={{1,0},{0,1},{3,2},{2,3},{7,4},{8,5},{9,6},{10,7},{6,10},{4,11},{13,12},{11,13},{14,14},{12,15}};
  for(unsigned i=0;i<sizeof m/sizeof m[0];i++) if(SDL_GameControllerGetButton(g,m[i].sdl)) *b|=1ull<<m[i].bit;
  if(SDL_GameControllerGetAxis(g,4)>7700) *b|=1ull<<8; if(SDL_GameControllerGetAxis(g,5)>7700) *b|=1ull<<9;
  /* SDL's Y axes point down, the Switch's up */
  i32 x=SDL_GameControllerGetAxis(g,0), y=-(i32)SDL_GameControllerGetAxis(g,1), x2=SDL_GameControllerGetAxis(g,2), y2=-(i32)SDL_GameControllerGetAxis(g,3);
  if(y>32767) y=32767; if(y2>32767) y2=32767;
  if(!*lx && !*ly){ *lx=dz(x); *ly=dz(y); } if(!*rx && !*ry){ *rx=dz(x2); *ry=dz(y2); }
}

/* ---------------------------------------------------------------- window */
static void set_fullscreen(int on){
  if(on==g_fullscreen || !g_win) return;
  SDL_SetWindowFullscreen(g_win, on? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
  g_fullscreen=on; }

static void set_title(const char* t){ if(g_win) SDL_SetWindowTitle(g_win,t); }

static const char* HELP=
  "SwitchRecomp - controls\n\n"
  "Controller: same as the Switch controller (buttons by position).\n\n"
  "Keyboard:\n"
  "  Arrows = D-Pad     W A S D = Left stick    I J K L = Right stick\n"
  "  X / Space = A    Z = B    C = X    V = Y\n"
  "  Q = L   E = R   1 = ZL   3 = ZR   Enter = +   Backspace = -\n\n"
  "F1 = this help   F3 = screenshot   F4 = FPS limit 60 / unlimited   F5 = diagnostic dump (trace)\n"
  "F8 = instant full-resolution screenshot (PNG in the captures folder)\n"
  "F11 / Alt+Enter = fullscreen   Esc = quit";

void video_init(const char* title){
  snprintf(g_title,sizeof g_title,"%s - SwitchRecomp  (F1 help)",title);
  if(!getenv("SWR_NO_GLTHREAD")) setenv("mesa_glthread","true",0);
  if(SDL_Init(SDL_INIT_VIDEO|SDL_INIT_GAMECONTROLLER)) fatal("Could not start SDL2 (%s). Is SDL2 installed?",SDL_GetError());
  SDL_SetHint("SDL_GAMECONTROLLER_USE_BUTTON_LABELS","0");
  SDL_SetHint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS","1");
  static const int vers[][2]={{4,6},{4,5},{4,4},{4,3},{4,1}};
  for(unsigned vi=0;vi<sizeof vers/sizeof vers[0] && !g_ctx;vi++){
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION,vers[vi][0]);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION,vers[vi][1]);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER,1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE,24);
    g_win=SDL_CreateWindow(g_title,SDL_WINDOWPOS_CENTERED,SDL_WINDOWPOS_CENTERED,g_ww,g_wh,SDL_WINDOW_OPENGL|SDL_WINDOW_RESIZABLE);
    if(!g_win){ LOG("window: SDL_CreateWindow failed (%s)\n",SDL_GetError()); continue; }
    g_ctx=SDL_GL_CreateContext(g_win);   /* Cocoa wants window+context on the main thread */
    if(!g_ctx){ LOG("window: no OpenGL %d.%d context (%s), trying an older one\n",vers[vi][0],vers[vi][1],SDL_GetError());
      SDL_DestroyWindow(g_win); g_win=NULL; continue; }
    LOG("window: OpenGL %d.%d core context\n",vers[vi][0],vers[vi][1]); }
  if(!g_win || !g_ctx) fatal("Your graphics driver has no OpenGL support for this display (tried OpenGL 4.3 and 4.1 core contexts).");
  SDL_GL_SetSwapInterval(0);   /* the runtime paces frames itself (fps_limit), like the other backends */
  pad_poll(&(u64){0},&(i32){0},&(i32){0},&(i32){0},&(i32){0});   /* log a pad that is already plugged in */
  if(g_want_fs) set_fullscreen(1);
  { int dw=0, dh=0; SDL_GL_GetDrawableSize(g_win,&dw,&dh); if(dw>0&&dh>0){ g_ww=dw; g_wh=dh; } }
  g_start=plat_ns();
  extern void gpu_gl_start(void); gpu_gl_start();
}

int backend_gl_create(void){
  extern int g_opt_vsync;
  if(!g_win || !g_ctx) return 0;
  if(SDL_GL_MakeCurrent(g_win,g_ctx)) return 0;
  SDL_GL_SetSwapInterval(g_opt_vsync? 1 : 0);
  return 1; }

void* backend_gl_proc(const char* n){ return (void*)SDL_GL_GetProcAddress(n); }

void backend_gl_swap(void){ if(g_win) SDL_GL_SwapWindow(g_win); }

/* no shared contexts through SDL2: shader compiles fall back to the GPU thread (see gpu_gl.c) */
int backend_gl_worker_current(void){ return 0; }

void backend_window_size(int* w, int* h){ *w=g_ww; *h=g_wh; }

void video_present_rgba(const u32* px, int w, int h, int stride){ extern void gpu_gl_present_cpu(const u32*,int,int,int); gpu_gl_present_cpu(px,w,h,stride); }

/* keys -> HidNpadButton bits, the same layout as on the other backends (stick keys in bits 40..47) */
static u64 keymap_down(const Uint8* ks){
  u64 b=0;
#define K(sc,bit) if(ks[sc]) b|=1ull<<bit
  K(SDL_SCANCODE_X,0); K(SDL_SCANCODE_SPACE,0);          /* A */
  K(SDL_SCANCODE_Z,1);                                    /* B */
  K(SDL_SCANCODE_C,2);                                    /* X */
  K(SDL_SCANCODE_V,3);                                    /* Y */
  K(SDL_SCANCODE_Q,6);                                    /* L */
  K(SDL_SCANCODE_E,7);                                    /* R */
  K(SDL_SCANCODE_1,8); K(SDL_SCANCODE_3,9);               /* ZL, ZR */
  K(SDL_SCANCODE_RETURN,10); K(SDL_SCANCODE_KP_ENTER,10); /* + */
  K(SDL_SCANCODE_BACKSPACE,11);                           /* - */
  K(SDL_SCANCODE_LEFT,12); K(SDL_SCANCODE_UP,13); K(SDL_SCANCODE_RIGHT,14); K(SDL_SCANCODE_DOWN,15);
  if(g_arrows_stick){ K(SDL_SCANCODE_LEFT,40); K(SDL_SCANCODE_UP,41); K(SDL_SCANCODE_RIGHT,42); K(SDL_SCANCODE_DOWN,43); }
  b&= ~g_bind_mask;   /* keys= override: listed bits lose their defaults, then the listed keys apply */
  for(int i=0;i<g_nbind;i++) if(g_bind[i].sc>=0 && ks[g_bind[i].sc]) b|=1ull<<g_bind[i].bit;
  for(int i=0;i<g_nremap;i++) if(ks[g_remap[i].sc]) b|=1ull<<g_remap[i].bit;
  K(SDL_SCANCODE_A,40); K(SDL_SCANCODE_W,41); K(SDL_SCANCODE_D,42); K(SDL_SCANCODE_S,43);
  K(SDL_SCANCODE_J,44); K(SDL_SCANCODE_I,45); K(SDL_SCANCODE_L,46); K(SDL_SCANCODE_K,47);
#undef K
  return b; }

int backend_last_key(void){ return g_last_key; }
int backend_key_seq(void){ return g_last_key_seq; }
int backend_mouse_click(int* x, int* y){ if(x)*x=g_mouse_x; if(y)*y=g_mouse_y; return g_mouse_seq; }
const char* backend_key_name(int code){ return SDL_GetScancodeName(code); }
void backend_toggle_fullscreen(void){ set_fullscreen(!g_fullscreen); }

static void key_down(SDL_KeyboardEvent* e){
  SDL_Scancode sc=e->keysym.scancode;
  if(!e->repeat){ g_last_key=sc; g_last_key_seq++; }
  if(sc==SDL_SCANCODE_RETURN && (e->keysym.mod&KMOD_ALT)){ set_fullscreen(!g_fullscreen); return; }
  if(sc==g_pause_sc){ extern volatile int g_pause_req; g_pause_req=1; return; }
  switch(sc){
    case SDL_SCANCODE_ESCAPE: g_quit=1; return;
    case SDL_SCANCODE_F11: set_fullscreen(!g_fullscreen); return;
    case SDL_SCANCODE_F1: LOG("%s\n",HELP); plat_message(HELP,0,0); return;
    case SDL_SCANCODE_F3: g_shot_req=1; return;
    case SDL_SCANCODE_F7: LOG("F7 video recording is only available on Windows\n"); return;
    case SDL_SCANCODE_F8: { extern volatile int g_shot8_req; g_shot8_req=1; } return;
    case SDL_SCANCODE_F5: { extern void gpu_gl_dump_rts(void); extern void kernel_dump_threads(void); extern __thread FILE* g_log_redirect;
        plat_mkdir("captures"); FILE* f=fopen("captures/threads.txt","w");
        if(f){ g_log_redirect=f; kernel_dump_threads(); g_log_redirect=NULL; fclose(f); }
        kernel_dump_threads(); gpu_gl_dump_rts(); } return;
    case SDL_SCANCODE_F9: { extern void state_trigger(int); state_trigger(0); } return;
    case SDL_SCANCODE_F10: { extern void state_trigger(int); state_trigger((e->keysym.mod&KMOD_SHIFT)? 2 : 1); } return;
    case SDL_SCANCODE_F4: { g_opt_fps= g_opt_fps==0? 1 : 0; char t[300]; snprintf(t,sizeof t,"%s  |  FPS limit: %s",g_title,g_opt_fps==0? "unlimited" : "60"); set_title(t);
        extern void ini_set(const char*, const char*); char v[8]; snprintf(v,sizeof v,"%d",g_opt_fps); ini_set("fps_limit",v); } return;
  }
}

static i32 axis_of(u64 b, int neg, int pos){ return ((b>>pos)&1? 32767:0) - ((b>>neg)&1? 32767:0); }

void video_poll(void){
  SDL_Event e;
  while(SDL_PollEvent(&e)){
    if(e.type==SDL_QUIT){ LOG("window: closed by the user\n"); g_quit=1; }
    else if(e.type==SDL_KEYDOWN && !e.key.repeat) key_down(&e.key);
    else if(e.type==SDL_MOUSEBUTTONDOWN && e.button.button==SDL_BUTTON_LEFT){
      g_mouse_x= g_ww? (int)(e.button.x*1280/g_ww) : e.button.x;
      g_mouse_y= g_wh? (int)(e.button.y*720/g_wh) : e.button.y;
      g_mouse_seq++; }
    else if(e.type==SDL_WINDOWEVENT && e.window.event==SDL_WINDOWEVENT_SIZE_CHANGED){
      int dw=0, dh=0; SDL_GL_GetDrawableSize(g_win,&dw,&dh);
      if(dw>0&&dh>0){ g_ww=dw; g_wh=dh; } }
  }
  const Uint8* ks=SDL_GetKeyboardState(NULL);
  int focused= (SDL_GetWindowFlags(g_win)&SDL_WINDOW_INPUT_FOCUS)!=0;
  u64 k= focused? keymap_down(ks) : 0, b=k&0xFFFFull;
  i32 lx=axis_of(k,40,42), ly=axis_of(k,43,41), rx=axis_of(k,44,46), ry=axis_of(k,47,45);
  pad_poll(&b,&lx,&ly,&rx,&ry);
  /* stick-as-button bits 16..23 */
  if(lx<-16000) b|=1ull<<16; if(ly>16000) b|=1ull<<17; if(lx>16000) b|=1ull<<18; if(ly<-16000) b|=1ull<<19;
  if(rx<-16000) b|=1ull<<20; if(ry>16000) b|=1ull<<21; if(rx>16000) b|=1ull<<22; if(ry<-16000) b|=1ull<<23;
  /* test input: --press=hex --press_at=ms, or --script=ms:hex,ms:hex,... */
  u64 el=(plat_ns()-g_start)/1000000ull;
  { static u64 at=~0ull; if(at==~0ull){ const char* ev=getenv("SWR_TDUMP_AT"); at= ev? strtoull(ev,NULL,10)*1000ull : 0; }
    if(at && el>=at){ static int n; const char* ev=getenv("SWR_TDUMP_EVERY"); at= ev && ++n<6? el+strtoull(ev,NULL,10)*1000ull : 0; extern void kernel_dump_threads(void); kernel_dump_threads(); } }
  if(g_press && el>=g_press_at && el<g_press_at+g_press_len) b|=g_press;
  if(g_script[0]){ const char* p=g_script; while(*p){ u64 t=strtoull(p,(char**)&p,10); if(*p!=':') break; p++; u64 m=strtoull(p,(char**)&p,16); if(el>=t && el<t+g_press_len) b|=m; if(*p==',') p++; } }
  g_pad.buttons=b; g_pad.lx=lx; g_pad.ly=ly; g_pad.rx=rx; g_pad.ry=ry;
}

void frontend_frame(void){
  extern u64 gpu_gl_screenshot(const char* path);
  if(g_shot_req){ g_shot_req=0; char p[300]; time_t now=time(NULL); struct tm t; localtime_r(&now,&t); plat_mkdir("captures");
    snprintf(p,sizeof p,"captures/screenshot_%04d%02d%02d_%02d%02d%02d",t.tm_year+1900,t.tm_mon+1,t.tm_mday,t.tm_hour,t.tm_min,t.tm_sec); gpu_gl_screenshot(p); }
  u64 el=plat_ns()-g_start;
  if((g_maxframes>=0 && g_frames>=g_maxframes) || (g_seconds && el>=(u64)g_seconds*1000000000ull)){
    u64 h=gpu_gl_screenshot(g_shot[0]? g_shot : NULL);
    fprintf(stderr,"\nframes=%d hash=%016llx\n",g_frames,(unsigned long long)h);
    extern void save_hints(void); save_hints(); fflush(NULL); _exit(0); }
}

int backend_glq_ok(void){ return 1; }   /* GL calls go through glq */
