/* SwitchRecomp - Copyright 2026 MZ Labs
   Licensed under the GNU Affero General Public License v3.0, see LICENSE.txt and NOTICE.txt.
   Forks and derived works have to keep the credit to SwitchRecomp by MZ Labs and the startup screen. */
/* GL function pointer loading */
#define SWR_GL_NOMACROS
#include "glfn.h"
#include <stddef.h>
#define X(T,n) T p_##n;
SWR_GL_FUNCS(X)
#undef X
PFNGLCLIPCONTROLPROC_ p_glClipControl;
PFNGLPROGRAMBINARYPROC p_glProgramBinary; PFNGLGETPROGRAMBINARYPROC p_glGetProgramBinary; PFNGLPROGRAMPARAMETERIPROC p_glProgramParameteri;
/* platforms stuck below OpenGL 4.3 (macOS stops at 4.1): the entry points this build needs that 4.1 has not got
   (compute dispatch, image binds, DSA creation, multi-draw indirect) get a no-op stub instead of failing the whole
   renderer, and the two instanced-draw variants with a base instance fall back to the ones without it (the base
   instance is dropped: gl_InstanceID then restarts at 0 for those draws, which is wrong only for draws that also
   pass a nonzero base instance). everything else on the missing list is 4.2+ the runtime only calls on paths
   (compute, traces) that degrade to nothing anyway */
static long swr_gl_stub(void){ return 0; }
typedef void (APIENTRY *PFNGLDRAWELEMENTSINSTANCEDBASEVERTEXPROC)(GLenum mode, GLsizei count, GLenum type, const void* indices, GLsizei instancecount, GLint basevertex);
static PFNGLDRAWELEMENTSINSTANCEDBASEVERTEXPROC p_glDrawElementsInstancedBaseVertex_;
typedef void (APIENTRY *PFNGLDRAWARRAYSINSTANCEDPROC_)(GLenum mode, GLint first, GLsizei count, GLsizei instancecount);
static PFNGLDRAWARRAYSINSTANCEDPROC_ p_glDrawArraysInstanced_;
static void swr_fallback_elems_base(GLenum mode, GLsizei count, GLenum type, const void* indices, GLsizei instancecount, GLint basevertex, GLuint baseinstance){
  (void)baseinstance; p_glDrawElementsInstancedBaseVertex_(mode,count,type,indices,instancecount,basevertex); }
static void swr_fallback_arrays_base(GLenum mode, GLint first, GLsizei count, GLsizei instancecount, GLuint baseinstance){
  (void)baseinstance; p_glDrawArraysInstanced_(mode,first,count,instancecount); }
int swr_gl_load(void* (*gp)(const char*)){
  int ok=1, missing=0;
#if defined(_WIN32)
  HMODULE gl=LoadLibraryA("opengl32.dll");
#define GETP(n) (gp(n)? gp(n) : (void*)GetProcAddress(gl,n))
#else
#define GETP(n) gp(n)
#endif
#define X(T,n) p_##n=(T)GETP(#n); if(!p_##n){ ok=0; missing++; }
  SWR_GL_FUNCS(X)
#undef X
  p_glClipControl=(PFNGLCLIPCONTROLPROC_)GETP("glClipControl");
  p_glProgramBinary=(PFNGLPROGRAMBINARYPROC)GETP("glProgramBinary"); p_glGetProgramBinary=(PFNGLGETPROGRAMBINARYPROC)GETP("glGetProgramBinary"); p_glProgramParameteri=(PFNGLPROGRAMPARAMETERIPROC)GETP("glProgramParameteri");
  p_glDrawElementsInstancedBaseVertex_=(PFNGLDRAWELEMENTSINSTANCEDBASEVERTEXPROC)GETP("glDrawElementsInstancedBaseVertex");
  p_glDrawArraysInstanced_=(PFNGLDRAWARRAYSINSTANCEDPROC_)GETP("glDrawArraysInstanced");
  if(!ok){
    /* stub what is missing so no call site dereferences null; the fallbacks above keep instanced draws working.
       a missing core function the game cannot draw without still loses, but that is not a load-time verdict */
    if(!p_glDrawElementsInstancedBaseVertexBaseInstance && p_glDrawElementsInstancedBaseVertex_)
      p_glDrawElementsInstancedBaseVertexBaseInstance=(PFNGLDRAWELEMENTSINSTANCEDBASEVERTEXBASEINSTANCEPROC)swr_fallback_elems_base;
    if(!p_glDrawArraysInstancedBaseInstance && p_glDrawArraysInstanced_)
      p_glDrawArraysInstancedBaseInstance=(PFNGLDRAWARRAYSINSTANCEDBASEINSTANCEPROC)swr_fallback_arrays_base;
#define X(T,n) if(!p_##n) p_##n=(T)swr_gl_stub;
    SWR_GL_FUNCS(X)
#undef X
    { extern void logf_(int,const char*,...); logf_(1,"OpenGL: %d entry points missing on this platform (stubbed; compute shaders and a few 4.3+ paths are unavailable)\n",missing); }
    return 1;
  }
  return ok;
}
