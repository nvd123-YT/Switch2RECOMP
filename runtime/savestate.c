/* SwitchRecomp - Copyright 2026 MZ Labs
   Licensed under the GNU Affero General Public License v3.0, see LICENSE.txt and NOTICE.txt.
   Forks and derived works have to keep the credit to SwitchRecomp by MZ Labs and the startup screen. */
/* savestates and rewind: park every guest thread at an SVC boundary (kernel.c), quiesce the GPU thread,
   then copy guest memory (sparse: only nonzero pages) and every thread's CPU state. restoring writes the
   memory back, puts the CPUs back and longjmps the threads into thread_body with those registers, so they
   re-run the SVC they parked at (or continue after it, for the ones woken out of a wait). the GPU's own
   textures are dropped and rebuilt from the restored memory.
   limits of v1, on purpose: kernel handles and sessions are the runtime's, not the snapshot's (a handle a
   thread opened after the state was taken may not mean the same thing after a load), audio queues keep
   playing what was queued, and a thread that does not reach an SVC or a kernel wait within the park
   timeout aborts the capture instead of being half-saved */
#include "rt.h"
#include <setjmp.h>
#include <sys/stat.h>
#if !defined(_WIN32)
#include <dlfcn.h>
#endif
#if defined(__linux__) || defined(__APPLE__)
#include <unistd.h>
#include <sys/mman.h>   /* mincore */
#endif

extern void gpu_gl_state_quiesce(void);
extern void gpu_gl_state_reset(void);
extern u64 guest_ns(void);
extern void swr_time_rebase(u64 guest_ns_now);
extern char g_exedir[1024];

int g_state_slot;
int g_opt_rewind=1;
static int g_rewind_interval=5, g_rewind_max_mb=512;
static char g_load_state[1024];
static int g_state_busy;

#define ST_MAGIC 0x31534D53u   /* SMS1 */
#define ST_VERSION 1

typedef struct { u8* p; size_t n, cap; } Vec;
static void vec_put(Vec* v, const void* d, size_t n){
  if(v->n+n>v->cap){ size_t nc=(v->n+n)*2+65536; v->p=realloc(v->p,nc); v->cap=nc; }
  memcpy(v->p+v->n,d,n); v->n+=n; }
static void vec_u32(Vec* v, u32 x){ vec_put(v,&x,4); }
static void vec_u64(Vec* v, u64 x){ vec_put(v,&x,8); }
static void vec_i32(Vec* v, i32 x){ vec_put(v,&x,4); }

typedef struct { Vec* v; u32 nblocks; } CapCtx;
extern int g_identity_mem;
#if defined(_WIN32) && defined(_MSC_VER)
#define CAP_TLS __declspec(thread)
#else
#define CAP_TLS __thread
#endif
static int page_nonzero(const u8* p, int force){
  static const u8 zero[4096];
#if defined(__linux__) || defined(__APPLE__)
  /* guest memory is one anonymous reservation: a page the guest never wrote was never faulted in and
     reads as all-zero, so untouched host pages can be skipped without reading them. scanning every
     reserved page instead cost seconds per capture on macOS (each read faults the page in). mincore
     reports residency per host page (bit 0 set = resident, on Linux and macOS alike; Apple Silicon
     host pages are 16K, so the answer is cached per host page). identity-mapped memory (Linux
     vulkan renderer) can be file-backed, where a non-resident page may still have contents: scan it */
  if(!force && !g_identity_mem){   /* force (module blocks): mincore can report an evicted-but-nonzero
                                      page as non-resident under memory pressure; trusting it zeroed
                                      code pages on restore (unsupported instruction 00000000) */
    static CAP_TLS const u8* hp_base; static CAP_TLS int hp_resident; static size_t hp_ps;   /* per scan worker */
    if(!hp_ps){ long v=sysconf(_SC_PAGESIZE); hp_ps= v>0? (size_t)v : 4096; }
    const u8* hp=(const u8*)((uintptr_t)p & ~(uintptr_t)(hp_ps-1));
    if(hp!=hp_base){ char vec=0; hp_base=hp;
      hp_resident= mincore(hp,hp_ps,&vec)!=0 ? 1 : (vec&1)!=0; }   /* query failed: scan it the safe way */
    if(!hp_resident) return 0;
  }
#endif
  return memcmp(p,zero,4096)!=0; }
/* the scan is the expensive part of a capture (every resident page is memcmped) and every guest
   thread is parked meanwhile, so scan big blocks in parallel: detached plat_threads with a
   condvar handshake (worker sets done, main reads results, then releases it to free itself) */
typedef struct { PMutex m; PCond cv; int done, release; const u8* base; u32 lo, hi; u32* idx; int n, cap; int force; } ScanJob;
static void scan_range(ScanJob* j){
  for(u32 i=j->lo;i<j->hi;i++) if(page_nonzero(j->base+(u64)i*4096, j->force)){
    if(j->n>=j->cap){ j->cap=j->cap? j->cap*2 : 1024; j->idx=realloc(j->idx,sizeof(u32)*j->cap); } j->idx[j->n++]=i; } }
static void scan_worker(void* p){
  ScanJob* j=p;
  scan_range(j);
  pm_lock(&j->m);
  j->done=1; pc_signal(&j->cv);
  while(!j->release) pc_wait(&j->cv,&j->m,-1);
  pm_unlock(&j->m);
  free(j);   /* idx ownership passed to the main thread */
}

static void cap_block(u64 addr, u64 size, u32 state, u32 perm, void* arg){
  CapCtx* c=arg; Vec* v=c->v; c->nblocks++;
  vec_u64(v,addr); vec_u64(v,size); vec_u32(v,state); vec_u32(v,perm);
  u32 npages=(u32)(size>>12);
  int force = (state==MS_CODE || state==MS_CODEDATA || state==MS_STATIC || state==MS_SHAREDCODE || state==MS_GENCODE || state==MS_CODEOUT);
  u32* idx=NULL; int nidx=0;
  int nw=0;
  if(npages>=8192){
    nw=plat_ncpu(); if(nw>8) nw=8; if(nw<2) nw=2;
  }
  if(nw>=2){
    ScanJob* jobs[8]; int spawned[8]={0};
    u32 chunk=(npages+nw-1)/nw;
    for(int w=0;w<nw;w++){
      ScanJob* j=calloc(1,sizeof *j);
      j->base=GP(addr); j->lo=w*chunk; j->hi= j->lo+chunk>npages? npages : j->lo+chunk; j->force=force;
      pm_init(&j->m); pc_init(&j->cv);
      jobs[w]=j;
      if(w>0) spawned[w]= plat_thread(scan_worker,j,(size_t)1<<20)==0;
    }
    scan_range(jobs[0]);
    for(int w=1;w<nw;w++) if(!spawned[w]) scan_range(jobs[w]);   /* spawn failed: do it here */
    for(int w=1;w<nw;w++) if(spawned[w]){
      pm_lock(&jobs[w]->m);
      while(!jobs[w]->done) pc_wait(&jobs[w]->cv,&jobs[w]->m,-1);
      pm_unlock(&jobs[w]->m);
    }
    int total=0;
    for(int w=0;w<nw;w++) total+=jobs[w]->n;
    idx=malloc(sizeof(u32)*(total?total:1)); nidx=0;
    for(int w=0;w<nw;w++){
      if(jobs[w]->n) memcpy(idx+nidx,jobs[w]->idx,sizeof(u32)*jobs[w]->n);
      nidx+=jobs[w]->n;
      free(jobs[w]->idx);
      if(spawned[w]){ pm_lock(&jobs[w]->m); jobs[w]->release=1; pc_signal(&jobs[w]->cv); pm_unlock(&jobs[w]->m); }
      else free(jobs[w]);
    }
  } else {
    int capidx=0;
    for(u32 i=0;i<npages;i++) if(page_nonzero(GP(addr+(u64)i*4096), force)){
      if(nidx>=capidx){ capidx=capidx?capidx*2:1024; idx=realloc(idx,sizeof(u32)*capidx); } idx[nidx++]=i; }
  }
  vec_u32(v,(u32)nidx);
  for(int i=0;i<nidx;i++) vec_u32(v,idx[i]);
  for(int i=0;i<nidx;i++) vec_put(v,GP(addr+(u64)idx[i]*4096),4096);
  free(idx);
}

static int state_capture_mem(void** out, size_t* outlen){
  static size_t cap_hint;
  u64 cap_t0=plat_ns();
  if(kernel_state_park_all(3000)) return -1;
  gpu_gl_state_quiesce();
  Vec v={0};
  if(cap_hint){ v.p=malloc(cap_hint); v.cap=cap_hint; }   /* last capture's size: no regrow copying */
  StateThread ths[256]; int nt=kernel_state_snapshot_threads(ths,256);
  vec_u32(&v,ST_MAGIC); vec_u32(&v,ST_VERSION); vec_u64(&v,g_title_id); vec_u64(&v,guest_ns());
  vec_u32(&v,(u32)nt);
  size_t nblk_at=v.n; vec_u32(&v,0);
  for(int i=0;i<nt;i++){ StateThread* t=&ths[i];
    /* a thread blocked in a kernel wait parked inside its SVC handler: its pc already points past the SVC,
       step it back so the restore re-runs the wait and re-registers instead of continuing with a fake result */
    if(t->cpu.thread){ KThread* kt=(KThread*)t->cpu.thread; if(kt->wait_kind!=0 && t->cpu.pc>=4) t->cpu.pc-=4; }
    vec_u64(&v,t->id); vec_u64(&v,t->entry); vec_u64(&v,t->arg); vec_u64(&v,t->stack_top); vec_u64(&v,t->tls);
    vec_i32(&v,t->prio); vec_i32(&v,t->core); vec_i32(&v,t->ideal); vec_u64(&v,t->affinity);
    vec_put(&v,t->cpu.x,sizeof t->cpu.x); vec_u64(&v,t->cpu.pc);
    vec_u32(&v,(t->cpu.n<<3)|(t->cpu.z<<2)|(t->cpu.cf<<1)|t->cpu.vf);
    vec_put(&v,t->cpu.v,sizeof t->cpu.v);
    vec_u32(&v,t->cpu.fpcr); vec_u32(&v,t->cpu.fpsr);
    vec_u64(&v,t->cpu.tpidr); vec_u64(&v,t->cpu.tpidrro);
    vec_u64(&v,t->cpu.excl_addr); vec_u64(&v,t->cpu.excl_val); vec_u64(&v,t->cpu.excl_val2);
    vec_u32(&v,t->cpu.excl_size); vec_u32(&v,t->cpu.excl_on); }
  { CapCtx cc={&v,0}; mem_blocks_each(cap_block,&cc); memcpy(v.p+nblk_at,&cc.nblocks,4); }
  *out=v.p; *outlen=v.n;
  cap_hint=v.n;
  { u64 ms=(plat_ns()-cap_t0)/1000000ull; if(ms>150) WARN("savestate: capture took %llu ms (the game was frozen that long)\n",(unsigned long long)ms); }
  kernel_state_resume_all();
  return 0;
}

/* ---- restore ---- */
typedef struct { const u8* p; size_t n, o; int err; } Rd;
static u32 rd_u32(Rd* r){ u32 x=0; if(r->o+4<=r->n){ memcpy(&x,r->p+r->o,4); r->o+=4; } else r->err=1; return x; }
static u64 rd_u64(Rd* r){ u64 x=0; if(r->o+8<=r->n){ memcpy(&x,r->p+r->o,8); r->o+=8; } else r->err=1; return x; }
static void rd_bytes(Rd* r, void* d, size_t n){ if(r->o+n<=r->n){ memcpy(d,r->p+r->o,n); r->o+=n; } else r->err=1; }

typedef struct { u64 addr, size; } BlkEnt;
typedef struct { BlkEnt* out; int n, cap; } CollectCtx;
static void collect_cb(u64 addr, u64 size, u32 state, u32 perm, void* arg){
  (void)state; (void)perm;
  CollectCtx* c=arg;
  if(c->n>=c->cap){ c->cap=c->cap?c->cap*2:128; c->out=realloc(c->out,sizeof(BlkEnt)*c->cap); }
  c->out[c->n].addr=addr; c->out[c->n].size=size; c->n++;
}

static int state_restore_mem(const void* buf, size_t len){
  Rd r={buf,len,0,0};
  u32 magic=rd_u32(&r), ver=rd_u32(&r);
  if(r.err || magic!=ST_MAGIC || ver!=ST_VERSION){ WARN("savestate: not a state file (magic/ver mismatch)\n"); return -1; }
  u64 tid=rd_u64(&r), gns=rd_u64(&r);
  if(tid && tid!=g_title_id) WARN("savestate: state is for title %llx, this game is %llx (restoring anyway)\n",(unsigned long long)tid,(unsigned long long)g_title_id);
  u32 nt=rd_u32(&r), nb=rd_u32(&r);
  if(r.err || nt>256 || nb>65536){ WARN("savestate: corrupt header\n"); return -1; }
  StateThread* ths=calloc(nt?nt:1,sizeof(StateThread));
  for(u32 i=0;i<nt && !r.err;i++){ StateThread* t=&ths[i];
    t->id=rd_u64(&r); t->entry=rd_u64(&r); t->arg=rd_u64(&r); t->stack_top=rd_u64(&r); t->tls=rd_u64(&r);
    t->prio=(i32)rd_u32(&r); t->core=(i32)rd_u32(&r); t->ideal=(i32)rd_u32(&r); t->affinity=rd_u64(&r);
    rd_bytes(&r,t->cpu.x,sizeof t->cpu.x); t->cpu.pc=rd_u64(&r);
    u32 fl=rd_u32(&r); t->cpu.n=(fl>>3)&1; t->cpu.z=(fl>>2)&1; t->cpu.cf=(fl>>1)&1; t->cpu.vf=fl&1;
    rd_bytes(&r,t->cpu.v,sizeof t->cpu.v);
    t->cpu.fpcr=rd_u32(&r); t->cpu.fpsr=rd_u32(&r);
    t->cpu.tpidr=rd_u64(&r); t->cpu.tpidrro=rd_u64(&r);
    t->cpu.excl_addr=rd_u64(&r); t->cpu.excl_val=rd_u64(&r); t->cpu.excl_val2=rd_u64(&r);
    t->cpu.excl_size=rd_u32(&r); t->cpu.excl_on=rd_u32(&r); }
  if(r.err){ free(ths); WARN("savestate: truncated thread section\n"); return -1; }
  /* remember where the blocks start; applying them needs the file parsed twice (unmap extras first) */
  size_t blocks_at=r.o;
  if(kernel_state_park_all(3000)){ free(ths); return -1; }
  gpu_gl_state_quiesce();
  /* unmap current blocks the snapshot does not have (their pages come back zeroed when remapped later) */
  { Rd r2={buf,len,blocks_at,0};
    /* first pass: collect snapshot block list */
    BlkEnt* want=NULL; int nwant=0, capwant=0;
    for(u32 i=0;i<nb && !r2.err;i++){ u64 a=rd_u64(&r2), s=rd_u64(&r2); rd_u32(&r2); rd_u32(&r2);
      u32 np=rd_u32(&r2); r2.o+= (size_t)np*4; r2.o+= (size_t)np*4096;
      if(r2.o>r2.n){ r2.err=1; break; }
      if(nwant>=capwant){ capwant=capwant?capwant*2:64; want=realloc(want,sizeof(BlkEnt)*capwant); }
      want[nwant].addr=a; want[nwant].size=s; nwant++; }
    if(r2.err){ free(want); free(ths); kernel_state_resume_all(); WARN("savestate: truncated block section\n"); return -1; }
    /* current blocks */
    { CollectCtx cc={0}; mem_blocks_each(collect_cb,&cc);
      for(int i=0;i<cc.n;i++){ int keep=0; for(int k=0;k<nwant;k++) if(want[k].addr==cc.out[i].addr && want[k].size==cc.out[i].size){ keep=1; break; }
        if(!keep) mem_unmap(cc.out[i].addr,cc.out[i].size); }
      free(cc.out); }
    free(want);
    /* second pass: map + zero + write present pages */
    r.o=blocks_at;
    for(u32 i=0;i<nb && !r.err;i++){ u64 a=rd_u64(&r), s=rd_u64(&r); u32 st=rd_u32(&r), pm=rd_u32(&r);
      u32 np=rd_u32(&r);
      MemBlock mb; mem_query(a,&mb);
      if(mb.state==MS_FREE || mb.addr!=a){ if(mem_map(a,s,st,pm)) { r.err=1; break; } }
      else if(mb.size!=s){ mem_unmap(mb.addr,mb.size); if(mem_map(a,s,st,pm)){ r.err=1; break; } }
      memset(GP(a),0,(size_t)s);
      u32* idx=malloc(sizeof(u32)*(np?np:1));
      for(u32 k=0;k<np;k++) idx[k]=rd_u32(&r);
      for(u32 k=0;k<np;k++){ if(r.o+4096>r.n){ r.err=1; break; } memcpy(GP(a+(u64)idx[k]*4096),r.p+r.o,4096); r.o+=4096; }
      free(idx); }
  }
  if(r.err){ free(ths); kernel_state_resume_all(); WARN("savestate: corrupt block data\n"); return -1; }
  kernel_state_restore_threads(ths,nt);
  free(ths);
  swr_time_rebase(gns);
  gpu_gl_state_reset();
  kernel_state_restore_resume();
  LOG("savestate: loaded\n");
  return 0;
}

/* ---- slots, rewind ring, triggers ---- */
/* disk states are zlib-wrapped ("SMSZ" + u64 raw length + deflate stream): a full
   in-level capture is ~100 MB raw but compresses to a fraction of that. Plain
   (legacy) files still load. Only the newest 3 slot files are kept on disk.
   zlib is dlopen'd at runtime (no link dependency: mingw has no libz, and a
   stock Windows may lack zlib1.dll — then states are simply written plain). */
typedef unsigned long (*z_bound_t)(unsigned long);
typedef int (*z_comp_t)(unsigned char*, unsigned long*, const unsigned char*, unsigned long, int);
typedef int (*z_uncomp_t)(unsigned char*, unsigned long*, const unsigned char*, unsigned long);
static z_bound_t z_bound_fn;
static z_comp_t z_comp_fn;
static z_uncomp_t z_uncomp_fn;
static int z_tried;
static void z_load(void){
  if(z_tried) return;
  z_tried = 1;
#if defined(_WIN32)
  HMODULE h = LoadLibraryA("zlib1.dll");
  if(h){
    z_bound_fn = (z_bound_t)(void*)GetProcAddress(h, "compressBound");
    z_comp_fn = (z_comp_t)(void*)GetProcAddress(h, "compress2");
    z_uncomp_fn = (z_uncomp_t)(void*)GetProcAddress(h, "uncompress");
  }
#else
  void* h = dlopen("libz.so.1", RTLD_NOW);
  if(!h) h = dlopen("libz.dylib", RTLD_NOW);
  if(h){
    z_bound_fn = (z_bound_t)(void*)dlsym(h, "compressBound");
    z_comp_fn = (z_comp_t)(void*)dlsym(h, "compress2");
    z_uncomp_fn = (z_uncomp_t)(void*)dlsym(h, "uncompress");
  }
#endif
}
static long long state_file_mtime(const char* p){
#if defined(_WIN32)
  WIN32_FILE_ATTRIBUTE_DATA a;
  if(!GetFileAttributesExA(p,GetFileExInfoStandard,&a)) return 0;
  return ((long long)a.ftLastWriteTime.dwHighDateTime<<32)|(long long)a.ftLastWriteTime.dwLowDateTime;
#else
  struct stat st; return stat(p,&st)? 0 : (long long)st.st_mtime;
#endif
}
static void prune_disk_states(void){
  char dirp[1200];
  snprintf(dirp,sizeof dirp,"%sstates",g_exedir);
  PDir d; if(plat_dir_open(&d,dirp)) return;
  struct { char name[64]; long long mt; } ents[256];
  int n=0;
  while(plat_dir_next(&d) && n<256){
    if(strncmp(d.name,"slot",4) || !strstr(d.name,".state")) continue;
    char p[1300]; snprintf(p,sizeof p,"%s/%s",dirp,d.name);
    snprintf(ents[n].name,sizeof ents[n].name,"%s",d.name);
    ents[n].mt=state_file_mtime(p);
    n++;
  }
  plat_dir_close(&d);
  for(int i=0;i<n;i++) for(int j=i+1;j<n;j++) if(ents[j].mt>ents[i].mt){
    char tn[64]; memcpy(tn,ents[i].name,64); memcpy(ents[i].name,ents[j].name,64); memcpy(ents[j].name,tn,64);
    long long tm=ents[i].mt; ents[i].mt=ents[j].mt; ents[j].mt=tm;
  }
  for(int i=3;i<n;i++){
    char p[1300]; snprintf(p,sizeof p,"%s/%s",dirp,ents[i].name);
    remove(p);
  }
}
static int state_write_file(const char* path, const void* buf, size_t len){
  char tmp[1200]; snprintf(tmp,sizeof tmp,"%s.tmp",path);
  { char d[1200]; snprintf(d,sizeof d,"%sstates",g_exedir); plat_mkdir(d); }
  /* compress big states (level 1: fast, still several-fold smaller) */
  const u8* out=(const u8*)buf; size_t outlen=len; u8* wrapped=NULL;
  z_load();
  if(z_comp_fn && z_bound_fn && len>65536){
    unsigned long clen=z_bound_fn((unsigned long)len);
    u8* comp=malloc(clen);
    if(comp && z_comp_fn(comp,&clen,(const u8*)buf,(unsigned long)len,1)==0){
      wrapped=malloc((size_t)clen+12);
      if(wrapped){
        memcpy(wrapped,"SMSZ",4); memcpy(wrapped+4,&len,8);
        memcpy(wrapped+12,comp,clen);
        out=wrapped; outlen=(size_t)clen+12;
      }
    }
    free(comp);
  }
  FILE* f=fopen(tmp,"wb"); if(!f){ free(wrapped); return -1; }
  int ok= fwrite(out,1,outlen,f)==outlen; fclose(f);
  free(wrapped);
  if(!ok){ remove(tmp); return -1; }
  remove(path);
  if(rename(tmp,path)){ remove(tmp); return -1; }
  prune_disk_states();
  return 0;
}
static void* state_read_file(const char* path, size_t* len){
  FILE* f=fopen(path,"rb"); if(!f) return NULL;
  fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET);
  if(n<=0){ fclose(f); return NULL; }
  void* b=malloc((size_t)n); if(fread(b,1,(size_t)n,f)!=(size_t)n){ free(b); fclose(f); return NULL; }
  fclose(f);
  if((size_t)n>=12 && !memcmp(b,"SMSZ",4)){
    u64 rawlen; memcpy(&rawlen,(u8*)b+4,8);
    void* dst=malloc(rawlen? (size_t)rawlen:1);
    if(!dst){ free(b); return NULL; }
    unsigned long dl=(unsigned long)rawlen;
    z_load();
    if(!z_uncomp_fn || z_uncomp_fn(dst,&dl,(const u8*)b+12,(unsigned long)n-12)!=0 || dl!=rawlen){ free(dst); free(b); return NULL; }
    free(b); *len=(size_t)rawlen; return dst;
  }
  *len=(size_t)n; return b;
}
static void slot_path(char* out, size_t cap, int slot){ snprintf(out,cap,"%sstates/slot%d.state",g_exedir,slot); }

static int state_save_slot(int slot){
  void* buf=NULL; size_t len=0;
  if(state_capture_mem(&buf,&len)) { WARN("savestate: capture failed\n"); return -1; }
  char p[1200]; slot_path(p,sizeof p,slot);
  int rc=state_write_file(p,buf,len); free(buf);
  if(rc) WARN("savestate: could not write %s\n",p);
  else LOG("savestate: saved slot %d (%llu MB)\n",slot,(unsigned long long)(len>>20));
  return rc;
}
static int state_load_slot(int slot){
  char p[1200]; slot_path(p,sizeof p,slot);
  size_t len=0; void* buf=state_read_file(p,&len);
  if(!buf){ WARN("savestate: no state in slot %d\n",slot); return -1; }
  int rc=state_restore_mem(buf,len); free(buf); return rc;
}

/* rewind ring: whole snapshots in memory, oldest dropped past the byte budget */
#define RW_MAX 64
static struct { u8* buf; size_t len; } g_rw[RW_MAX];
static int g_rw_n; static size_t g_rw_bytes;
static void rw_push(void* buf, size_t len){
  if(g_rw_n>=RW_MAX){ free(g_rw[0].buf); g_rw_bytes-=g_rw[0].len; memmove(&g_rw[0],&g_rw[1],sizeof g_rw[0]*(RW_MAX-1)); g_rw_n--; }
  while(g_rw_n && g_rw_bytes+len>(size_t)g_rewind_max_mb*1024*1024){ free(g_rw[0].buf); g_rw_bytes-=g_rw[0].len; memmove(&g_rw[0],&g_rw[1],sizeof g_rw[0]*(--g_rw_n)); }
  if(len>(size_t)g_rewind_max_mb*1024*1024){ free(buf); return; }
  g_rw[g_rw_n].buf=buf; g_rw[g_rw_n].len=len; g_rw_n++; g_rw_bytes+=len;
}
static int rw_rewind(void){
  if(!g_rw_n){ WARN("savestate: rewind ring is empty\n"); return -1; }
  g_rw_n--; void* buf=g_rw[g_rw_n].buf; size_t len=g_rw[g_rw_n].len; g_rw_bytes-=len;
  int rc=state_restore_mem(buf,len); free(buf); return rc;
}

void state_trigger(int load){
  if(g_state_busy) return;
  g_state_busy=1;
  if(load==2) rw_rewind();
  else if(load) state_load_slot(g_state_slot);
  else state_save_slot(g_state_slot);
  g_state_busy=0;
}

static u64 g_rw_next;
void state_tick(void){
  if(g_state_busy) return;
  /* SWR_STATE_TEST=1: save at 8 s, load back at 14 s, rewind-step at 20 s (smoke test for CI and debugging) */
  { static u64 t0; static int stage;
    if(getenv("SWR_STATE_TEST")){
      if(!t0) t0=plat_ns();
      u64 el=(plat_ns()-t0)/1000000ull;
      if(stage==0 && el>8000){ stage=1; g_state_busy=1; state_save_slot(99); g_state_busy=0; }
      else if(stage==1 && el>14000){ stage=2; g_state_busy=1; state_load_slot(99); g_state_busy=0; }
      else if(stage==2 && el>20000){ stage=3; g_state_busy=1; rw_rewind(); g_state_busy=0; }
    } }
  /* SWR_SAVES="slot@ms,slot@ms": save those slots at those elapsed times (memory-scan / cheat hunting) */
  { static u64 t0; static char spec[256]; static int parsed, fired[16];
    const char* e=getenv("SWR_SAVES");
    if(e && !parsed){
      parsed=1; snprintf(spec,sizeof spec,"%s",e);
      if(!t0) t0=plat_ns();
    }
    if(parsed && spec[0]){
      u64 el=(plat_ns()-t0)/1000000ull;
      char buf[256]; snprintf(buf,sizeof buf,"%s",spec);
      int i=0; char* saveptr=NULL;
      for(char* tok=strtok_r(buf,",",&saveptr); tok; tok=strtok_r(NULL,",",&saveptr), i++){
        if(i>=16) break;
        if(fired[i]) continue;
        int slot; long ms;
        if(sscanf(tok,"%d@%ld",&slot,&ms)==2 && el>=(u64)ms){
          fired[i]=1; g_state_busy=1; state_save_slot(slot); g_state_busy=0;
        }
      }
    } }
  if(g_load_state[0]){ char p[1024]; strncpy(p,g_load_state,sizeof p-1); p[sizeof p-1]=0; g_load_state[0]=0;
    size_t len=0; void* buf=state_read_file(p,&len);
    if(buf){ g_state_busy=1; state_restore_mem(buf,len); free(buf); g_state_busy=0; }
    else WARN("savestate: load_state %s not found\n",p); }
  if(g_opt_rewind){
    u64 now=plat_ns();
    if(!g_rw_next) g_rw_next=now+(u64)g_rewind_interval*1000000000ull;
    else if(now>=g_rw_next && !g_state_busy){
      void* buf=NULL; size_t len=0;
      if(!state_capture_mem(&buf,&len)) rw_push(buf,len);
      g_rw_next=plat_ns()+(u64)g_rewind_interval*1000000000ull;   /* from the END of the capture: scheduling
        from its start re-fired ~1 s after a multi-second capture finished, so the game ran only in the gaps */ }
  }
}

void state_ini(const char* k, const char* v){
  if(!strcmp(k,"state_slot")) g_state_slot=atoi(v);
  else if(!strcmp(k,"rewind")) g_opt_rewind=atoi(v);
  else if(!strcmp(k,"rewind_interval")){ int n=atoi(v); if(n>=1) g_rewind_interval=n; }
  else if(!strcmp(k,"rewind_max_mb")){ int n=atoi(v); if(n>=16) g_rewind_max_mb=n; }
  else if(!strcmp(k,"load_state")) strncpy(g_load_state,v,sizeof g_load_state-1);
}
