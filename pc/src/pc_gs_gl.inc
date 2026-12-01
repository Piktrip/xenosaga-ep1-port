/*
 * PC port: GS on the GPU (OpenGL 4.3), see pc/docs/gpu-renderer.md.
 *
 * Included at the end of pc_gs.c (one TU: it shares the front end's
 * registers, swizzle tables and page helpers). The front end calls gsgl_*
 * where it now feeds the software rasterizer, when gs_gl is set:
 *   gs_gl = 1  GL only (gs_sw_off: the software GS does nothing)
 *   gs_gl = 2  both, from the same stream (comparison, XENO_PC_GS_THREADS=0)
 *
 * Stage 1a: GS local memory lives in a 4 MiB SSBO with the real swizzled
 * layout. Host->local uploads, local->local copies and CLUT loads run as
 * compute shaders on it, with addressing ported line for line from
 * addr32/addr16/addr8/addr4 and read_raw/write_raw.
 * Stage 1b (see "Stage 1b: drawing" below): primitives are drawn at 1x into
 * render targets kept coherent with that memory page by page. In comparison
 * mode, the pages the software GS draws into are excluded from the memory
 * comparison (gsgl_note_draw); the frames are compared as images instead
 * (gsgl_compare_frames).
 *
 * GL functions are loaded through SDL_GL_GetProcAddress (no -lGL).
 */
#include <SDL2/SDL.h>
#define GL_GLEXT_PROTOTYPES 0
#include <GL/glcorearb.h>

int gs_gl, gs_sw_off;

#define GLFUNCS(X) \
    X(PFNGLGETSTRINGPROC, glGetString) \
    X(PFNGLGETERRORPROC, glGetError) \
    X(PFNGLENABLEPROC, glEnable) \
    X(PFNGLFINISHPROC, glFinish) \
    X(PFNGLGENBUFFERSPROC, glGenBuffers) \
    X(PFNGLBINDBUFFERPROC, glBindBuffer) \
    X(PFNGLBUFFERDATAPROC, glBufferData) \
    X(PFNGLBUFFERSUBDATAPROC, glBufferSubData) \
    X(PFNGLGETBUFFERSUBDATAPROC, glGetBufferSubData) \
    X(PFNGLBINDBUFFERBASEPROC, glBindBufferBase) \
    X(PFNGLCOPYBUFFERSUBDATAPROC, glCopyBufferSubData) \
    X(PFNGLCREATESHADERPROC, glCreateShader) \
    X(PFNGLSHADERSOURCEPROC, glShaderSource) \
    X(PFNGLCOMPILESHADERPROC, glCompileShader) \
    X(PFNGLGETSHADERIVPROC, glGetShaderiv) \
    X(PFNGLGETSHADERINFOLOGPROC, glGetShaderInfoLog) \
    X(PFNGLDELETESHADERPROC, glDeleteShader) \
    X(PFNGLCREATEPROGRAMPROC, glCreateProgram) \
    X(PFNGLATTACHSHADERPROC, glAttachShader) \
    X(PFNGLLINKPROGRAMPROC, glLinkProgram) \
    X(PFNGLGETPROGRAMIVPROC, glGetProgramiv) \
    X(PFNGLGETPROGRAMINFOLOGPROC, glGetProgramInfoLog) \
    X(PFNGLUSEPROGRAMPROC, glUseProgram) \
    X(PFNGLGETUNIFORMLOCATIONPROC, glGetUniformLocation) \
    X(PFNGLUNIFORM1UIVPROC, glUniform1uiv) \
    X(PFNGLDISPATCHCOMPUTEPROC, glDispatchCompute) \
    X(PFNGLMEMORYBARRIERPROC, glMemoryBarrier) \
    X(PFNGLDISABLEPROC, glDisable) \
    X(PFNGLGENTEXTURESPROC, glGenTextures) \
    X(PFNGLBINDTEXTUREPROC, glBindTexture) \
    X(PFNGLTEXSTORAGE2DPROC, glTexStorage2D) \
    X(PFNGLTEXPARAMETERIPROC, glTexParameteri) \
    X(PFNGLDELETETEXTURESPROC, glDeleteTextures) \
    X(PFNGLACTIVETEXTUREPROC, glActiveTexture) \
    X(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers) \
    X(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer) \
    X(PFNGLFRAMEBUFFERTEXTURE2DPROC, glFramebufferTexture2D) \
    X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, glCheckFramebufferStatus) \
    X(PFNGLDRAWBUFFERPROC, glDrawBuffer) \
    X(PFNGLVIEWPORTPROC, glViewport) \
    X(PFNGLSCISSORPROC, glScissor) \
    X(PFNGLDEPTHFUNCPROC, glDepthFunc) \
    X(PFNGLDEPTHMASKPROC, glDepthMask) \
    X(PFNGLCOLORMASKPROC, glColorMask) \
    X(PFNGLBLENDFUNCSEPARATEPROC, glBlendFuncSeparate) \
    X(PFNGLBLENDEQUATIONSEPARATEPROC, glBlendEquationSeparate) \
    X(PFNGLGENVERTEXARRAYSPROC, glGenVertexArrays) \
    X(PFNGLBINDVERTEXARRAYPROC, glBindVertexArray) \
    X(PFNGLVERTEXATTRIBPOINTERPROC, glVertexAttribPointer) \
    X(PFNGLVERTEXATTRIBIPOINTERPROC, glVertexAttribIPointer) \
    X(PFNGLENABLEVERTEXATTRIBARRAYPROC, glEnableVertexAttribArray) \
    X(PFNGLDRAWARRAYSPROC, glDrawArrays) \
    X(PFNGLFENCESYNCPROC, glFenceSync) \
    X(PFNGLCLIENTWAITSYNCPROC, glClientWaitSync) \
    X(PFNGLDELETESYNCPROC, glDeleteSync) \
    X(PFNGLFLUSHPROC, glFlush) \
    X(PFNGLUNIFORM1IVPROC, glUniform1iv) \
    X(PFNGLUNIFORM1IPROC, glUniform1i) \
    X(PFNGLPOINTSIZEPROC, glPointSize) \
    X(PFNGLCOPYIMAGESUBDATAPROC, glCopyImageSubData) \
    X(PFNGLWAITSYNCPROC, glWaitSync) \
    X(PFNGLCLEARCOLORPROC, glClearColor) \
    X(PFNGLCLEARPROC, glClear) \
    X(PFNGLTEXSUBIMAGE2DPROC, glTexSubImage2D) \
    X(PFNGLUNIFORM4FVPROC, glUniform4fv) \
    X(PFNGLGENERATEMIPMAPPROC, glGenerateMipmap) \
    X(PFNGLGETTEXIMAGEPROC, glGetTexImage) \
    X(PFNGLLINEWIDTHPROC, glLineWidth)

#define GLDECL(t, n) static t p_##n;
GLFUNCS(GLDECL)
#undef GLDECL
static PFNGLDEBUGMESSAGECALLBACKPROC p_glDebugMessageCallback;
static PFNGLCLIPCONTROLPROC p_glClipControl;        /* 4.5 / ARB_clip_control */
static PFNGLTEXTUREBARRIERPROC p_glTextureBarrier;  /* 4.5 / ARB or NV_texture_barrier */
#define GL(n) p_##n

/* ---- state ---- */
static SDL_Window *gl_win;
/* XENO_PC_GL_SCALE: targets are gl_scale x the GS size (fixed at setup) */
static int gl_scale = 1;
static volatile int gl_windowed;   /* gsgl_set_windowed: a window will show the frames */
static SDL_GLContext gl_ctx;
static int gl_ready;
static GLuint gl_mem;           /* binding 0: GS local memory, 1M words */
static GLuint gl_src;           /* binding 1: transfer bytes */
static GLuint gl_tmp;           /* binding 2: copy / squeeze rectangle */
static GLuint gl_clut;          /* binding 3: CLUT rows, 512 words each */
static GLuint gl_out;           /* binding 4: display decode output */
static GLuint gl_cqbuf;         /* binding 5: queued CLUT loads */
#define GL_CQ_MAX 2048
static uint32_t gl_cq[GL_CQ_MAX * 44], gl_cq_bs[32];
static unsigned int gl_cq_n, gl_cq_base;
enum { P_UPLOAD, P_GATHER, P_SCATTER, P_SQUEEZE, P_CLUT, P_DECODE, P_RESOLVE, P_COUNT };
static GLuint gl_prog[P_COUNT];
static GLint gl_uloc[P_COUNT];

#define GL_SRC_BYTES (16u << 20)
#define GL_TMP_WORDS (2048u * 2048u / 4u)
#define GL_CLUT_ROWS 8192u
static uint8_t *gl_trx_buf;     /* bytes of the transfer in progress */
static struct {
    int active, ws;
    TrxState st;
    uint32_t got, expected;
} gtrx;
static uint32_t gl_cbp0, gl_cbp1;
static unsigned int gl_clut_row;     /* current CLUT row (0: all zero at start) */

/* comparison (gs_gl == 2): pages the software GS drew into, which the GL
 * memory therefore cannot match yet, and the CLUT rows expected */
static uint8_t gl_drawn[NPAGES];
static uint32_t *gl_clut_ref;        /* GL_CLUT_ROWS x 512, 0 = row not to compare */
static uint8_t *gl_clut_ok;
unsigned int gsgl_stat[8];           /* uploads, copies, clut rows, squeezes */

/* ---- shaders ---- */
static const char *glsl_common =
    "layout(local_size_x = 64) in;\n"
    "layout(std430, binding = 0) coherent buffer Mem { uint mem[]; };\n"
    "layout(std430, binding = 1) readonly buffer Src { uint src[]; };\n"
    "layout(std430, binding = 2) buffer Tmp { uint tmp[]; };\n"
    "layout(std430, binding = 3) buffer Clut { uint cl[]; };\n"
    "layout(std430, binding = 4) writeonly buffer Out { uint outp[]; };\n"
    "uniform uint u[16];\n"
    "uint gid() { return (gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x) * 64u + gl_LocalInvocationID.x; }\n";

/* local memory as the fragment shaders see it */
static const char *glsl_frag_mem =
    "layout(std430, binding = 0) readonly buffer Mem { uint mem[]; };\n"
    "layout(std430, binding = 3) readonly buffer Clut { uint cl[]; };\n";

static const char *glsl_addr =
    "const uint MEMMASK = 0xFFFFFu;\n"
    /* addressing: pc_gs.c addr32/addr16/addr8/addr4 */
    "uint addr32(uint bp, uint bw, int x, int y, bool z) {\n"
    "  uint page = uint(y >> 5) * bw + uint(x >> 6);\n"
    "  uint b = z ? blkz32[((y >> 3) & 3) * 8 + ((x >> 3) & 7)] : blk32[((y >> 3) & 3) * 8 + ((x >> 3) & 7)];\n"
    "  return ((bp + page * 32u + b) * 64u + col32[(y & 7) * 8 + (x & 7)]) & MEMMASK; }\n"
    "uint addr16(uint bp, uint bw, int x, int y, uint t) {\n"
    "  uint page = uint(y >> 6) * bw + uint(x >> 6);\n"
    "  uint i = uint(((y >> 3) & 7) * 4 + ((x >> 4) & 3));\n"
    "  uint b = t == 0u ? blk16[i] : t == 1u ? blk16s[i] : t == 2u ? blkz16[i] : blkz16s[i];\n"
    "  return ((bp + page * 32u + b) * 128u + col16[(y & 7) * 16 + (x & 15)]) & (MEMMASK * 2u + 1u); }\n"
    "uint addr8(uint bp, uint bw, int x, int y) {\n"
    "  uint pw = (bw >> 1) != 0u ? bw >> 1 : 1u;\n"
    "  uint page = uint(y >> 6) * pw + uint(x >> 7);\n"
    "  return ((bp + page * 32u + blk32[((y >> 4) & 3) * 8 + ((x >> 4) & 7)]) * 256u + col8[(y & 15) * 16 + (x & 15)]) & (MEMMASK * 4u + 3u); }\n"
    "uint addr4(uint bp, uint bw, int x, int y) {\n"
    "  uint pw = (bw >> 1) != 0u ? bw >> 1 : 1u;\n"
    "  uint page = uint(y >> 7) * pw + uint(x >> 7);\n"
    "  return ((bp + page * 32u + blk16[((y >> 4) & 7) * 4 + ((x >> 5) & 3)]) * 512u + col4[(y & 15) * 32 + (x & 31)]) & (MEMMASK * 8u + 7u); }\n"
    /* read_raw / write_raw (sub-word stores are atomic: neighbours share a word) */
    "uint rd16(uint h) { return (mem[h >> 1] >> ((h & 1u) * 16u)) & 0xFFFFu; }\n"
    "uint rd8(uint b) { return (mem[b >> 2] >> ((b & 3u) * 8u)) & 0xFFu; }\n"
    "uint rd4(uint n) { return (mem[n >> 3] >> ((n & 7u) * 4u)) & 15u; }\n"
    "uint read_raw(uint bp, uint bw, uint psm, int x, int y) {\n"
    "  switch (psm) {\n"
    "  case 0x00u: case 0x01u: return mem[addr32(bp, bw, x, y, false)];\n"
    "  case 0x30u: case 0x31u: return mem[addr32(bp, bw, x, y, true)];\n"
    "  case 0x02u: return rd16(addr16(bp, bw, x, y, 0u));\n"
    "  case 0x0Au: return rd16(addr16(bp, bw, x, y, 1u));\n"
    "  case 0x32u: return rd16(addr16(bp, bw, x, y, 2u));\n"
    "  case 0x3Au: return rd16(addr16(bp, bw, x, y, 3u));\n"
    "  case 0x13u: return rd8(addr8(bp, bw, x, y));\n"
    "  case 0x14u: return rd4(addr4(bp, bw, x, y));\n"
    "  case 0x1Bu: return mem[addr32(bp, bw, x, y, false)] >> 24;\n"
    "  case 0x24u: return (mem[addr32(bp, bw, x, y, false)] >> 24) & 15u;\n"
    "  case 0x2Cu: return mem[addr32(bp, bw, x, y, false)] >> 28;\n"
    "  }\n"
    "  return 0u; }\n"
    "uint c16to32(uint v) { return (v & 31u) << 3 | ((v >> 5) & 31u) << 11 | ((v >> 10) & 31u) << 19 | ((v & 0x8000u) != 0u ? 0x80000000u : 0u); }\n"
    "uint c32to16(uint c) { return ((c >> 3) & 31u) | (((c >> 11) & 31u) << 5) | (((c >> 19) & 31u) << 10) | ((c >> 16) & 0x8000u); }\n";

static const char *glsl_write =
    "void wrbits(uint w, uint sh, uint m, uint v) { atomicAnd(mem[w], ~(m << sh)); atomicOr(mem[w], (v & m) << sh); }\n"
    "void write_raw(uint bp, uint bw, uint psm, int x, int y, uint v) {\n"
    "  uint a;\n"
    "  switch (psm) {\n"
    "  case 0x00u: mem[addr32(bp, bw, x, y, false)] = v; break;\n"
    "  case 0x30u: mem[addr32(bp, bw, x, y, true)] = v; break;\n"
    "  case 0x01u: a = addr32(bp, bw, x, y, false); mem[a] = (mem[a] & 0xFF000000u) | (v & 0xFFFFFFu); break;\n"
    "  case 0x31u: a = addr32(bp, bw, x, y, true); mem[a] = (mem[a] & 0xFF000000u) | (v & 0xFFFFFFu); break;\n"
    "  case 0x02u: a = addr16(bp, bw, x, y, 0u); wrbits(a >> 1, (a & 1u) * 16u, 0xFFFFu, v); break;\n"
    "  case 0x0Au: a = addr16(bp, bw, x, y, 1u); wrbits(a >> 1, (a & 1u) * 16u, 0xFFFFu, v); break;\n"
    "  case 0x32u: a = addr16(bp, bw, x, y, 2u); wrbits(a >> 1, (a & 1u) * 16u, 0xFFFFu, v); break;\n"
    "  case 0x3Au: a = addr16(bp, bw, x, y, 3u); wrbits(a >> 1, (a & 1u) * 16u, 0xFFFFu, v); break;\n"
    "  case 0x13u: a = addr8(bp, bw, x, y); wrbits(a >> 2, (a & 3u) * 8u, 0xFFu, v); break;\n"
    "  case 0x14u: a = addr4(bp, bw, x, y); wrbits(a >> 3, (a & 7u) * 4u, 15u, v); break;\n"
    "  case 0x1Bu: a = addr32(bp, bw, x, y, false); mem[a] = (mem[a] & 0x00FFFFFFu) | (v << 24); break;\n"
    "  case 0x24u: a = addr32(bp, bw, x, y, false); mem[a] = (mem[a] & 0xF0FFFFFFu) | ((v & 15u) << 24); break;\n"
    "  case 0x2Cu: a = addr32(bp, bw, x, y, false); mem[a] = (mem[a] & 0x0FFFFFFFu) | ((v & 15u) << 28); break;\n"
    "  }\n"
    "}\n"
    "uint srcbyte(uint k) { return (src[k >> 2] >> ((k & 3u) * 8u)) & 0xFFu; }\n";

/* u[]: bp bw psm sx sy w h nbytes npix */
static const char *glsl_upload =
    "void main() {\n"
    "  uint i = gid(), bp = u[0], bw = u[1], psm = u[2], w = u[5], h = u[6], nb = u[7];\n"
    "  if (i >= u[8]) return;\n"
    "  uint x = w == 0u ? 0u : i % w, y = w == 0u ? i : i / w, v;\n"
    "  if (y >= h) return;\n"
    "  switch (psm) {\n"
    "  case 0x01u: case 0x31u:\n"
    "    if (i * 3u + 3u > nb) return;\n"
    "    v = srcbyte(i * 3u) | srcbyte(i * 3u + 1u) << 8 | srcbyte(i * 3u + 2u) << 16; break;\n"
    "  case 0x02u: case 0x0Au: case 0x32u: case 0x3Au:\n"
    "    if (i * 2u + 2u > nb) return;\n"
    "    v = srcbyte(i * 2u) | srcbyte(i * 2u + 1u) << 8; break;\n"
    "  case 0x13u: case 0x1Bu:\n"
    "    if (i + 1u > nb) return;\n"
    "    v = srcbyte(i); break;\n"
    "  case 0x14u: case 0x24u: case 0x2Cu:\n"
    "    if ((i >> 1) + 1u > nb) return;\n"
    "    v = (srcbyte(i >> 1) >> ((i & 1u) * 4u)) & 15u; break;\n"
    "  default:\n"
    "    if (i * 4u + 4u > nb) return;\n"
    "    v = src[i]; break;\n"
    "  }\n"
    "  write_raw(bp, bw, psm, int((u[3] + x) & 2047u), int((u[4] + y) & 2047u), v);\n"
    "}\n";

/* u[]: bp bw psm sx sy w h -> tmp[y * w + x] = raw pixel */
static const char *glsl_gather =
    "void main() {\n"
    "  uint i = gid(), w = u[5];\n"
    "  if (i >= w * u[6]) return;\n"
    "  tmp[i] = read_raw(u[0], u[1], u[2], int((u[3] + i % w) & 2047u), int((u[4] + i / w) & 2047u));\n"
    "}\n";

static const char *glsl_scatter =
    "void main() {\n"
    "  uint i = gid(), w = u[5];\n"
    "  if (i >= w * u[6]) return;\n"
    "  write_raw(u[0], u[1], u[2], int((u[3] + i % w) & 2047u), int((u[4] + i / w) & 2047u), tmp[i]);\n"
    "}\n";

/* ws_squeeze_rect after a gather of the rectangle: same float arithmetic; the
 * source column of each x comes from the CPU in src[] (GLSL division is not
 * correctly rounded) */
static const char *glsl_squeeze =
    "void main() {\n"
    "  uint i = gid(), w = u[5];\n"
    "  if (i >= w * u[6]) return;\n"
    "  int x = int(i % w), y = int(i / w), iw = int(w);\n"
    "  precise float sxf = uintBitsToFloat(src[x]);\n"
    "  uint o = 0u;\n"
    "  if (sxf > -0.5 && sxf < float(iw) - 0.5) {\n"
    "    int x0 = sxf < 0.0 ? 0 : int(sxf), x1 = x0 + 1 < iw ? x0 + 1 : iw - 1;\n"
    "    precise float fr = sxf < 0.0 ? 0.0 : sxf - float(x0);\n"
    "    uint a = tmp[uint(y) * w + uint(x0)], b = tmp[uint(y) * w + uint(x1)];\n"
    "    for (uint k = 0u; k < 32u; k += 8u) {\n"
    "      precise float f = float((a >> k) & 255u) * (1.0 - fr) + float((b >> k) & 255u) * fr + 0.5;\n"
    "      o |= uint(f) << k;\n"
    "    }\n"
    "  }\n"
    "  write_raw(u[0], u[1], u[2], int((u[3] + uint(x)) & 2047u), int((u[4] + uint(y)) & 2047u), o);\n"
    "}\n";

/* Queued clut_loads, all built in one dispatch (gl_clut_dispatch). Per queued
 * load j, 44 words in cq[]: n8 cbp cpsm csm csa cbw cou cov row, then for
 * each 16-entry block of its 512-entry CLUT buffer the queued load that last
 * wrote it (~0: the base row u[0], before the first queued load). u[1]: count. */
static const char *glsl_clut =
    "layout(std430, binding = 5) readonly buffer Cq { uint cq[]; };\n"
    "void main() {\n"
    "  uint i = gid();\n"
    "  if (i >= u[1] * 512u) return;\n"
    "  uint j = i >> 9, o = i & 511u, b = j * 44u, src = cq[b + 12u + (o >> 4)], v;\n"
    "  if (src == 0xFFFFFFFFu) v = cl[u[0] * 512u + o];\n"
    "  else {\n"
    "    uint q = src * 44u, n8 = cq[q], cbp = cq[q + 1u], cpsm = cq[q + 2u], csm = cq[q + 3u], csa = cq[q + 4u];\n"
    "    int e = n8 != 0u ? int(o) : int((o - csa * 16u) & 511u);\n"
    "    if (csm == 0u) {\n"
    "      int x, y;\n"
    "      if (n8 != 0u) { int jj = (e & 0xE7) | ((e & 0x08) << 1) | ((e & 0x10) >> 1); x = jj & 15; y = jj >> 4; }\n"
    "      else { x = e & 7; y = e >> 3; }\n"
    "      v = read_raw(cbp, 1u, (cpsm == 0u || cpsm == 1u) ? 0u : cpsm, x, y);\n"
    "    } else {\n"
    "      v = read_raw(cbp, cq[q + 5u], cpsm == 0u ? 0u : cpsm, int(cq[q + 6u]) + e, int(cq[q + 7u]));\n"
    "    }\n"
    "  }\n"
    "  cl[cq[b + 8u] * 512u + o] = v;\n"
    "}\n";

/* gs_read_rect32: u[]: bp bw psm x0 y0 w h */
static const char *glsl_decode =
    "void main() {\n"
    "  uint i = gid(), w = u[5];\n"
    "  if (i >= w * u[6]) return;\n"
    "  uint psm = u[2], v = read_raw(u[0], u[1], psm, int(u[3] + i % w), int(u[4] + i / w));\n"
    "  if (psm == 0x02u || psm == 0x0Au)\n"
    "    v = (v & 31u) << 3 | ((v >> 5) & 31u) << 11 | ((v >> 10) & 31u) << 19 | ((v & 0x8000u) != 0u ? 0x80000000u : 0u);\n"
    "  outp[i] = v | 0xFF000000u;\n"
    "}\n";

/* the swizzle tables of pc_gs.c as GLSL constants */
static void glsl_tables(char *b, size_t n)
{
    size_t o = 0;
    int i;

#define ARR(name, src, cnt) do { \
        o += snprintf(b + o, n - o, "const uint %s[%d] = uint[](", name, cnt); \
        for (i = 0; i < cnt; i++) \
            o += snprintf(b + o, n - o, "%s%uu", i ? "," : "", (unsigned)(src)[i]); \
        o += snprintf(b + o, n - o, ");\n"); \
    } while (0)
    ARR("blk32", &blk32[0][0], 32);
    ARR("blkz32", &blkz32[0][0], 32);
    ARR("blk16", &blk16[0][0], 32);
    ARR("blk16s", &blk16s[0][0], 32);
    ARR("blkz16", &blkz16[0][0], 32);
    ARR("blkz16s", &blkz16s[0][0], 32);
    ARR("col32", &col32[0][0], 64);
    ARR("col16", &col16[0][0], 128);
    ARR("col8", &col8[0][0], 256);
    ARR("col4", &col4[0][0], 512);
#undef ARR
}

static char glsl_tab[16384];

static GLuint gl_shader(GLenum type, const char *const *srcs, int n, const char *name)
{
    GLuint s = GL(glCreateShader)(type);
    GLint ok;
    char log[4096];

    GL(glShaderSource)(s, n, srcs, NULL);
    GL(glCompileShader)(s);
    GL(glGetShaderiv)(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        GL(glGetShaderInfoLog)(s, sizeof(log), NULL, log);
        pc_log("gsgl: shader %s: %s", name, log);
        exit(1);
    }
    return s;
}

static GLuint gl_link(GLuint a, GLuint b, const char *name)
{
    GLuint p = GL(glCreateProgram)();
    GLint ok;
    char log[4096];

    GL(glAttachShader)(p, a);
    if (b)
        GL(glAttachShader)(p, b);
    GL(glLinkProgram)(p);
    GL(glGetProgramiv)(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        GL(glGetProgramInfoLog)(p, sizeof(log), NULL, log);
        pc_log("gsgl: link %s: %s", name, log);
        exit(1);
    }
    GL(glDeleteShader)(a);
    if (b)
        GL(glDeleteShader)(b);
    return p;
}

static GLuint gl_compute(const char *body, const char *name)
{
    char sdef[40];
    const char *srcs[7] = { "#version 430\n", sdef, glsl_tab, glsl_common, glsl_addr, glsl_write, body };

    snprintf(sdef, sizeof(sdef), "#define GSCALE %d\n", gl_scale);
    if (!glsl_tab[0])
        glsl_tables(glsl_tab, sizeof(glsl_tab));
    return gl_link(gl_shader(GL_COMPUTE_SHADER, srcs, 7, name), 0, name);
}

static void APIENTRY gl_debug_cb(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei len,
                                 const GLchar *msg, const void *user)
{
    (void)source; (void)id; (void)len; (void)user;
    if (severity == GL_DEBUG_SEVERITY_NOTIFICATION)
        return;
    pc_log("gsgl: GL %s: %s", type == GL_DEBUG_TYPE_ERROR ? "error" : "debug", msg);
}

static GLuint gl_buffer(GLsizeiptr bytes, const void *data)
{
    GLuint b;

    GL(glGenBuffers)(1, &b);
    GL(glBindBuffer)(GL_SHADER_STORAGE_BUFFER, b);
    GL(glBufferData)(GL_SHADER_STORAGE_BUFFER, bytes, data, GL_DYNAMIC_DRAW);
    return b;
}

/* Creates the context on the calling thread (the one running the GS front
 * end) against win, or a hidden window of its own when win is NULL, and
 * starts from the current contents of gs_mem. */
static const char *glsl_resolve;
static void gl_draw_init(void);

/* The context, on any thread (the game: the device thread, before its own
 * window and renderer exist): a hidden window of its own, made current on
 * the calling thread. gsgl_release hands it over; gsgl_setup makes it current
 * on the thread that will use it. */
/* XENO_PC_RENDERER=gl (read here, not from gs_gl: the device thread starts
 * from an earlier constructor than the one in pc_gs.c that sets gs_gl) */
int gsgl_wanted(void)
{
    const char *r = getenv("XENO_PC_RENDERER");

    return r && !strcmp(r, "gl") && !getenv("XENO_PC_NO_GIF_THREAD");
}

static volatile int gl_ctx_ready, gl_ctx_tried;
static int gsgl_context_try(void);
/* HD replacements are bindless handles in the per-vertex state record. The
 * handle must be the same across a draw call (ARB_bindless_texture: dynamically
 * uniform); NVIDIA tolerates a different one per primitive, AMD (radeonsi,
 * Steam Deck) samples another primitive's texture (the text-box artifacts of
 * trilogy-port issue #3). Set: batches with different replacements are never
 * merged into one draw. Off on NVIDIA; XENO_PC_GL_HDSPLIT=0/1 overrides. */
static int gl_hd_split = 1;

int gsgl_context(void)
{
    int ok = gsgl_context_try();

    if (!ok) {
        pc_log("gsgl: no OpenGL context for the GPU GS");
        __atomic_store_n(&gl_ctx_tried, 1, __ATOMIC_RELEASE);
    }
    return ok;      /* current here: gsgl_release or gsgl_present_init hands it over */
}

static int gsgl_context_try(void)
{
    if (gl_ctx_ready)
        return 1;
    /* X11 first: without the 32-bit egl-wayland library of NVIDIA's driver a
     * Wayland window gets Mesa's software rasterizer (llvmpipe) */
    if (!getenv("SDL_VIDEODRIVER") || !*getenv("SDL_VIDEODRIVER"))
        SDL_SetHint(SDL_HINT_VIDEODRIVER, "x11,wayland");
    if (!SDL_WasInit(SDL_INIT_VIDEO) && SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        pc_log("gsgl: SDL video: %s", SDL_GetError());
        return 0;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, getenv("XENO_PC_GL_DEBUG") ? SDL_GL_CONTEXT_DEBUG_FLAG : 0);
    gl_win = SDL_CreateWindow("gsgl", 0, 0, 64, 64, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (!gl_win || !(gl_ctx = SDL_GL_CreateContext(gl_win))) {
        pc_log("gsgl: no OpenGL 4.3 core context: %s", SDL_GetError());
        SDL_GL_ResetAttributes();
        return 0;
    }
    SDL_GL_ResetAttributes();   /* the game window's renderer picks its own */
#define GLLOAD(t, n) if (!(p_##n = (t)SDL_GL_GetProcAddress(#n))) { pc_log("gsgl: missing %s", #n); return 0; }
    GLFUNCS(GLLOAD)
#undef GLLOAD
    p_glDebugMessageCallback = (PFNGLDEBUGMESSAGECALLBACKPROC)SDL_GL_GetProcAddress("glDebugMessageCallback");
    pc_log("gsgl: %s / %s", GL(glGetString)(GL_RENDERER), GL(glGetString)(GL_VERSION));
    if (strstr((const char *)GL(glGetString)(GL_RENDERER), "llvmpipe") || strstr((const char *)GL(glGetString)(GL_RENDERER), "softpipe"))
        pc_log("gsgl: warning: this is a software OpenGL rasterizer, not the GPU (32-bit GL driver missing for this display?)");
    {
        const char *vendor = (const char *)GL(glGetString)(GL_VENDOR), *e = getenv("XENO_PC_GL_HDSPLIT");

        gl_hd_split = e && *e ? *e != '0' : !(vendor && strstr(vendor, "NVIDIA"));
        pc_log("gsgl: vendor %s, HD replacements %s", vendor ? vendor : "?",
               gl_hd_split ? "one per draw call" : "may share a draw call");
    }
    gl_ctx_ready = 1;
    return 1;
}

/* Releases the context from the creating thread. */
void gsgl_release(void)
{
    if (gl_ctx_ready)
        SDL_GL_MakeCurrent(gl_win, NULL);
    __atomic_store_n(&gl_ctx_tried, 1, __ATOMIC_RELEASE);  /* the GIF thread may take it */
}

/* A window will show the frames (pc_video.c, before gsgl_context): only then
 * does XENO_PC_GL_SCALE=auto (the default) render above 1x. */
void gsgl_set_windowed(int on)
{
    __atomic_store_n(&gl_windowed, on, __ATOMIC_RELEASE);
}

/* XENO_PC_GL_SCALE=<1..6>, or auto: the desktop's height over the 448 lines
 * of the picture, at most 3 (1080p: 3, 768p: 2), in widescreen too (the
 * 1536-wide buffer is stretched to 1920 at 1080p). Headless and gsreplay: 1.
 * 3 is the default ceiling because the GPU time grows with the square: the
 * draws of the KOS-MOS scene after movie 1001_1 take 0.37 ms per game frame
 * at 1x on an RTX 3080, 1.5 at 3, 2.3 at 4 and 3.4 at 5, and a GTX 1050 Ti
 * is about ten times slower. Odd scales also resolve exactly (the centre
 * fragment of each GS pixel is its sample point). */
static int gl_pick_scale(void)
{
    const char *e = getenv("XENO_PC_GL_SCALE");
    SDL_DisplayMode dm;
    int n, h;

    if (e && *e && strcmp(e, "auto") != 0) {
        n = atoi(e);
        n = n < 1 ? 1 : n > 6 ? 6 : n;
    } else if (!__atomic_load_n(&gl_windowed, __ATOMIC_ACQUIRE)) {
        n = 1;
    } else {
        h = SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.h > 0 ? dm.h : 1080;
        n = (h + 447) / 448;
        if (n > 3)
            n = 3;
        if (n < 1)
            n = 1;
    }
    pc_log("gsgl: drawing at %dx (XENO_PC_GL_SCALE=%s)", n, e && *e ? e : "auto");
    return n;
}

/* On the thread that runs the GS front end: programs, buffers, initial memory. */
int gsgl_setup(void)
{
    static const char *const names[P_COUNT] = { "upload", "gather", "scatter", "squeeze", "clut", "decode", "resolve" };
    const char *bodies[P_COUNT] = { glsl_upload, glsl_gather, glsl_scatter, glsl_squeeze, glsl_clut, glsl_decode, glsl_resolve };
    int k;

    if (gl_ready)
        return 1;
    if (!gl_ctx_ready || SDL_GL_MakeCurrent(gl_win, gl_ctx) != 0) {
        pc_log("gsgl: cannot make the context current: %s", SDL_GetError());
        return 0;
    }
    if (getenv("XENO_PC_GL_DEBUG") && p_glDebugMessageCallback) {
        GL(glEnable)(GL_DEBUG_OUTPUT_SYNCHRONOUS);
        p_glDebugMessageCallback(gl_debug_cb, NULL);
    }
    gl_scale = gl_pick_scale();
    for (k = 0; k < P_COUNT; k++) {
        gl_prog[k] = gl_compute(bodies[k], names[k]);
        gl_uloc[k] = GL(glGetUniformLocation)(gl_prog[k], "u");
    }
    gl_mem = gl_buffer(sizeof(gs_mem), gs_mem);
    gl_src = gl_buffer(GL_SRC_BYTES, NULL);
    gl_tmp = gl_buffer(GL_TMP_WORDS * 4, NULL);
    {
        void *z = calloc(GL_CLUT_ROWS, 2048);
        gl_clut = gl_buffer((GLsizeiptr)GL_CLUT_ROWS * 2048, z);
        free(z);
    }
    gl_out = gl_buffer(1024 * 1024 * 4, NULL);
    gl_cqbuf = gl_buffer(sizeof(gl_cq), NULL);
    GL(glBindBufferBase)(GL_SHADER_STORAGE_BUFFER, 0, gl_mem);
    GL(glBindBufferBase)(GL_SHADER_STORAGE_BUFFER, 1, gl_src);
    GL(glBindBufferBase)(GL_SHADER_STORAGE_BUFFER, 2, gl_tmp);
    GL(glBindBufferBase)(GL_SHADER_STORAGE_BUFFER, 3, gl_clut);
    GL(glBindBufferBase)(GL_SHADER_STORAGE_BUFFER, 4, gl_out);
    GL(glBindBufferBase)(GL_SHADER_STORAGE_BUFFER, 5, gl_cqbuf);
    gl_trx_buf = malloc(GL_SRC_BYTES + 4);
    gl_draw_init();
    gl_ready = 1;
    return 1;
}

/* The game's GIF thread, before its first GIF data (XENO_PC_RENDERER=gl): take
 * over the context pc_video_init created. Without one, the software GS runs
 * here instead (single-threaded). */
static int gsgl_thread_start(void)
{
    int n;

    if (gl_ready)
        return 1;
    /* the game sends GIF data from its own thread long before the device
     * thread starts (pc_video_init makes the context): wait for it; the GIF
     * queue holds what arrives meanwhile */
    for (n = 0; !__atomic_load_n(&gl_ctx_tried, __ATOMIC_ACQUIRE); n++) {
        if (n == 20000)
            pc_log("gsgl: still waiting for the device thread's GL context");
        usleep(1000);
    }
    if (gsgl_setup())
        return 1;
    pc_log("gsgl: no GPU renderer, falling back to the software GS");
    gs_gl = 0;
    gs_sw_off = 0;
    return 0;
}

/* gsreplay: everything on the calling thread (win is unused). */
int gsgl_init(SDL_Window *win)
{
    (void)win;
    return gsgl_context() && gsgl_setup();
}

static void gs_prog_dirty(void);

/* one invocation per item, 64 per group, groups laid out in 2D */
static void gl_run(int prog, const uint32_t *u, int nu, uint32_t items)
{
    uint32_t groups = (items + 63) / 64, gx = groups < 65535 ? groups : 65535, gy = (groups + gx - 1) / gx;

    if (!items)
        return;
    GL(glUseProgram)(gl_prog[prog]);
    gs_prog_dirty();
    GL(glUniform1uiv)(gl_uloc[prog], nu, u);
    /* the draws before it read the memory this may write (textures, CLUTs):
     * without the barrier radeonsi (Steam Deck) starts the dispatch while
     * they still run, and they sample the new data (a save thumbnail half
     * replaced by the picture drawn before it, trilogy-port issue #3) */
    GL(glMemoryBarrier)(GL_SHADER_STORAGE_BARRIER_BIT);
    GL(glDispatchCompute)(gx, gy, 1);
    GL(glMemoryBarrier)(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
}

/* ==================================================================== */
/* Stage 1b: drawing.                                                    */
/*                                                                       */
/* Every FRAME / ZBUF drawn to becomes a target: a GL texture (RGBA8, or */
/* DEPTH32F for Z, depth = Z / 2^24, Z32 / 2^32) at 1x. Per 8 KiB page,  */
/* pg_owner says which target holds newer pixels than local memory:      */
/*  - a draw claims its targets' pages (other owners are resolved first, */
/*    overlapping targets go stale, a stale target is reloaded first);   */
/*  - anything reading local memory (texture sampling, CLUT loads,       */
/*    copies, the display) resolves the owners of the pages it reads:    */
/*    the target is written back into memory with its own swizzle;       */
/*  - uploads and copies into memory resolve, then make overlapping      */
/*    targets stale.                                                     */
/* A draw that samples its own target therefore reads the memory as it   */
/* was before the draw (snapshot semantics; the software GS reads back   */
/* texels the same sprite already wrote, see fbk_prepare).               */
/* Draws are batched while the pipeline state stays the same; the        */
/* fragment shader repeats shade_tex / draw_pixel's integer arithmetic   */
/* and samples textures straight from local memory and the CLUT rows.    */
/* ==================================================================== */

#define SLIST(X) X(S_TW) X(S_TH) X(S_ZBITS) X(S_ZMODE) X(S_TME) X(S_FST) X(S_IIP) X(S_TFX) X(S_TCC) \
    X(S_FGE) X(S_FOGR) X(S_FOGG) X(S_FOGB) X(S_APASS) X(S_ATST) X(S_AREF) X(S_TBP) X(S_TBW) X(S_TPSM) \
    X(S_TWID) X(S_THEI) X(S_WMS) X(S_WMT) X(S_MINU) X(S_MAXU) X(S_MINV) X(S_MAXV) X(S_LINEAR) X(S_TA0) \
    X(S_TA1) X(S_AEM) X(S_CSA) X(S_CLUTROW) X(S_CLUT16) X(S_BLEND) X(S_CA) X(S_DS) X(S_CSEL) X(S_FIX) \
    X(S_FMODE) X(S_SNEG) X(S_PABE) X(S_FBA) X(S_AMSB) X(S_CT16) \
    X(S_FETCH) X(S_BA) X(S_BB) X(S_BD) X(S_CLAMP) X(S_FBMSK) X(S_DATE) X(S_DATM) X(S_KOUT) X(S_ATEN) X(S_RSELF) \
    X(S_HD) X(S_HDLO) X(S_HDHI) X(S_HDX0) X(S_HDY0) X(S_HDW) X(S_HDH)
#define SENUM(n) n,
enum { SLIST(SENUM) S_COUNT };
#undef SENUM

static const char *glsl_vs =
    "layout(location = 0) in vec2 a_pos;\n"
    "layout(location = 1) in uint a_z;\n"
    "layout(location = 2) in vec4 a_col;\n"
    "layout(location = 3) in float a_fog;\n"
    "layout(location = 4) in vec3 a_stq;\n"
    "layout(location = 5) in vec2 a_uv;\n"
    "layout(location = 6) in uint a_sid;\n"
    "layout(std430, binding = 6) readonly buffer Sst { int sst[]; };\n"
    "#define SS(i) sst[int(a_sid) * S_COUNT + (i)]\n"
    "flat out uint v_sid;\n"
    "noperspective out vec4 v_col; flat out vec4 v_colf; noperspective out float v_fog;\n"
    "noperspective out vec3 v_stq; noperspective out vec2 v_uv; noperspective out float v_zm;\n"
    "void main() {\n"
    "  v_sid = a_sid;\n"
    "  float zs = SS(S_ZBITS) == 32 ? 1.0 / 4294967296.0 : 1.0 / 16777216.0;\n"
    "  v_col = a_col; v_colf = a_col; v_fog = a_fog; v_stq = a_stq; v_uv = a_uv;\n"
    "  v_zm = float(a_z & (SS(S_ZBITS) == 16 ? 0xFFFFu : 0xFFFFFFu)) * zs;\n"
    "  float d = SS(S_ZMODE) != 0 ? 0.0 : min(float(a_z) * zs, 1.0);\n"
    "  gl_Position = vec4((a_pos.x + 0.5) / float(SS(S_TW)) * 2.0 - 1.0,\n"
    "                     YSIGN * ((a_pos.y + 0.5) / float(SS(S_TH)) * 2.0 - 1.0), ZMAP(d), 1.0);\n"
    "}\n";

static const char *glsl_fs =
    "noperspective in vec4 v_col; flat in vec4 v_colf; noperspective in float v_fog;\n"
    "noperspective in vec3 v_stq; noperspective in vec2 v_uv; noperspective in float v_zm;\n"
    "flat in uint v_sid;\n"
    "layout(std430, binding = 6) readonly buffer Sst { int sst[]; };\n"
    "#define SS(i) sst[int(v_sid) * S_COUNT + (i)]\n"
    "uniform int u_apass;\n"
    "layout(binding = 1) uniform sampler2D dtex;\n"
    "layout(binding = 2) uniform sampler2D stex;\n"
    "layout(location = 0, index = 0) out vec4 o0;\n"
    "layout(location = 0, index = 1) out vec4 o1;\n"
    "uint expand16(uint c) {\n"
    "  uint rgb = c16to32(c) & 0xFFFFFFu;\n"
    "  if ((c & 0x8000u) != 0u) return rgb | uint(SS(S_TA1)) << 24;\n"
    "  return rgb | ((SS(S_AEM) != 0 && rgb == 0u) ? 0u : uint(SS(S_TA0))) << 24; }\n"
    "uint texel(int x, int y) {\n"
    "  uint tbp = uint(SS(S_TBP)), tbw = uint(SS(S_TBW)), psm = uint(SS(S_TPSM)), v, row = uint(SS(S_CLUTROW)) * 512u;\n"
    /* the frame it draws into, upscaled: the snapshot at this fragment's place in the texel's block */
    "#if GSCALE > 1\n"
    "  if (SS(S_RSELF) != 0) {\n"
    "    v = packUnorm4x8(texelFetch(stex, ivec2(x, y) * GSCALE + ivec2(gl_FragCoord.xy) % GSCALE, 0));\n"
    "    if (psm == 0x00u) return v;\n"
    "    v &= 0xFFFFFFu; return v | ((SS(S_AEM) != 0 && v == 0u) ? 0u : uint(SS(S_TA0))) << 24;\n"
    "  }\n"
    "#endif\n"
    "  switch (psm) {\n"
    "  case 0x00u: case 0x30u: return read_raw(tbp, tbw, psm, x, y);\n"
    "  case 0x01u: case 0x31u: v = read_raw(tbp, tbw, psm, x, y) & 0xFFFFFFu;\n"
    "    return v | ((SS(S_AEM) != 0 && v == 0u) ? 0u : uint(SS(S_TA0))) << 24;\n"
    "  case 0x02u: case 0x0Au: case 0x32u: case 0x3Au: return expand16(read_raw(tbp, tbw, psm, x, y));\n"
    "  case 0x13u: case 0x1Bu: v = cl[row + read_raw(tbp, tbw, psm, x, y)];\n"
    "    return SS(S_CLUT16) != 0 ? expand16(v) : v;\n"
    "  case 0x14u: case 0x24u: case 0x2Cu: v = cl[row + ((uint(SS(S_CSA)) * 16u + read_raw(tbp, tbw, psm, x, y)) & 511u)];\n"
    "    return SS(S_CLUT16) != 0 ? expand16(v) : v;\n"
    "  }\n"
    "  return 0u; }\n"
    "int wrapc(int c, int size, int mode, int minv, int maxv) {\n"
    "  if (mode == 0) return c & (size - 1);\n"
    "  if (mode == 1) return c < 0 ? 0 : c >= size ? size - 1 : c;\n"
    "  if (mode == 2) return c < minv ? minv : c > maxv ? maxv : c;\n"
    "  return (c & minv) | maxv; }\n"
    "void tex_axis(float u, int size, int wm, int minv, int maxv, out int ca, out int cb, out int w) {\n"
    /* nearest: the GS's texture coordinates are fixed point and land exactly
     * on texel edges (a sprite's first row at v = 128.0); float interpolation
     * can give 127.99998, the texel before (another piece of the atlas: the
     * blue lines along the text box). A 1/4096 texel bias keeps them on it. */
    "  if (SS(S_LINEAR) == 0) { ca = cb = wrapc(int(floor(u + 1.0 / 4096.0)), size, wm, minv, maxv); w = 0; }\n"
    "  else { precise float fu = u - 0.5; int x0 = int(floor(fu)); precise float fr = (fu - float(x0)) * 256.0;\n"
    "    w = int(fr); ca = wrapc(x0, size, wm, minv, maxv); cb = wrapc(x0 + 1, size, wm, minv, maxv); } }\n"
    "uint sample_at(int xa, int xb, int ax, int ya, int yb, int ay) {\n"
    "  if (SS(S_LINEAR) == 0) return texel(xa, ya);\n"
    "  uint t00 = texel(xa, ya), t10 = texel(xb, ya), t01 = texel(xa, yb), t11 = texel(xb, yb), o = 0u;\n"
    "  for (int sh = 0; sh < 32; sh += 8) {\n"
    "    int a = int((t00 >> sh) & 255u), b = int((t10 >> sh) & 255u), c = int((t01 >> sh) & 255u), d = int((t11 >> sh) & 255u);\n"
    "    int top = a * (256 - ax) + b * ax, bot = c * (256 - ax) + d * ax;\n"
    "    o |= uint(((top * (256 - ay) + bot * ay) >> 16) & 255) << sh;\n"
    "  }\n"
    "  return o; }\n"
    /* HD replacement (pc_gs_hdtex.inc): bindless, over the texels it covers */
    "#ifdef HDTEX\n"
    "float hd_axis(float u, int size, int wm, int minv, int maxv, int x0, int w) {\n"
    "  if (wm == 0) u = u - floor(u / float(size)) * float(size);\n"
    "  else if (wm == 1) u = clamp(u, 0.0, float(size));\n"
    "  else if (wm == 2) u = clamp(u, float(minv), float(maxv + 1));\n"
    "  else { float fl = floor(u); u = float((int(fl) & minv) | maxv) + (u - fl); }\n"
    "  return (u - float(x0)) / float(w); }\n"
    /* gx/gy: dFdx/dFdy of u/v taken by the caller where every pixel of the
     * 2x2 quad runs (one primitive). Here they would sit under the per-pixel
     * soft test: undefined there, garbage on AMD (trilogy-port issue #3). */
    "uint hd_sample(float u, float v, vec2 gx, vec2 gy, bool soft) {\n"
    "  sampler2D hs = sampler2D(uvec2(uint(SS(S_HDLO)), uint(SS(S_HDHI))));\n"
    "  vec2 sz = vec2(float(SS(S_HDW)), float(SS(S_HDH)));\n"
    "  vec2 c = vec2(hd_axis(u, SS(S_TWID), SS(S_WMS), SS(S_MINU), SS(S_MAXU), SS(S_HDX0), SS(S_HDW)),\n"
    "                hd_axis(v, SS(S_THEI), SS(S_WMT), SS(S_MINV), SS(S_MAXV), SS(S_HDY0), SS(S_HDH)));\n"
    "  vec4 t = textureGrad(hs, c, gx / sz, gy / sz);\n"
    /* soft-shadow replacements (the fonts): the game's shadow pass, drawn
     * dark, samples 2 mip levels down (a blur of about one texel) */
    "  if (soft) t = textureGrad(hs, c, gx * 4.0 / sz, gy * 4.0 / sz);\n"
    "#ifdef HDTINT\n"
    "  t.gb *= 0.4;\n"           /* XENO_PC_TEXTURE_TINT: replacements drawn red */
    "#endif\n"
    "  return packUnorm4x8(t); }\n"
    "#define HD_PICK(x) (SS(S_HD) != 0 ? hd_sample(hu, hv, hgx, hgy, SS(S_HD) == 2 && c.r + c.g + c.b < 96.0) : (x))\n"
    "#else\n"
    "#define HD_PICK(x) (x)\n"
    "#endif\n"
    "void main() {\n"
    "  vec4 c = SS(S_IIP) != 0 ? v_col : v_colf;\n"
    "  int r = int(c.r), g = int(c.g), b = int(c.b), a = int(c.a);\n"
    "  float hdcov = 1.0;\n"   /* soft-shadow replacements: coverage, blended over the destination */
    "  if (SS(S_TME) != 0) {\n"
    "    float u, v;\n"
    "    if (SS(S_FST) != 0) { u = v_uv.x; v = v_uv.y; }\n"
    "    else { float q = v_stq.z != 0.0 ? v_stq.z : 1e-30; u = v_stq.x / q * float(SS(S_TWID)); v = v_stq.y / q * float(SS(S_THEI)); }\n"
    "    float hu = u, hv = v;\n"     /* HD replacement: unsnapped (pc_gs_hdtex.inc) */
    "    vec2 hgx = vec2(dFdx(hu), dFdx(hv)), hgy = vec2(dFdy(hu), dFdy(hv));\n"
    /* upscaled, nearest: every fragment of a GS pixel reads the texel the
     * GS samples at that pixel's point (the centre of its GSCALE x GSCALE
     * block), so masks read back from the frame line up with it */
    "#if GSCALE > 1\n"
    "    if (SS(S_LINEAR) == 0) {\n"
    "      vec2 off = vec2(ivec2(gl_FragCoord.xy) % GSCALE) + 0.5 - float(GSCALE) * 0.5;\n"
    "      vec2 dx = vec2(dFdx(u), dFdx(v)), dy = vec2(dFdy(u), dFdy(v));\n"
    "      u -= dx.x * off.x + dy.x * off.y; v -= dx.y * off.x + dy.y * off.y;\n"
    "    }\n"
    "#endif\n"
    /* FST, nearest: the GS steps U/V in 1/16 texel; the interpolated float
     * lands a hair under a texel edge on a sprite's first row or column
     * (128.0 -> 127.9999) and picks the neighbouring frame piece's texel
     * (stray lines along the dialogue box) */
    "    if (SS(S_FST) != 0 && SS(S_LINEAR) == 0) { u = floor(u * 16.0 + 0.5) * 0.0625; v = floor(v * 16.0 + 0.5) * 0.0625; }\n"
    "    int xa, xb, ax, ya, yb, ay;\n"
    "    tex_axis(u, SS(S_TWID), SS(S_WMS), SS(S_MINU), SS(S_MAXU), xa, xb, ax);\n"
    "    tex_axis(v, SS(S_THEI), SS(S_WMT), SS(S_MINV), SS(S_MAXV), ya, yb, ay);\n"
    "    uint t = HD_PICK(sample_at(xa, xb, ax, ya, yb, ay));\n"
    /* (the fonts blend by the destination's alpha and only alpha-test
     * theirs, which would draw every texel of a soft edge at full strength:
     * the texture's alpha is applied as coverage over the destination) */
    "    if (SS(S_HD) == 2) hdcov = clamp(float(t >> 24) / 128.0, 0.0, 1.0);\n"
    "    int tr = int(t & 255u), tg = int((t >> 8) & 255u), tb = int((t >> 16) & 255u), ta = int(t >> 24);\n"
    "    if (SS(S_TFX) == 0) { r = (r * tr) >> 7; g = (g * tg) >> 7; b = (b * tb) >> 7; if (SS(S_TCC) != 0) a = (a * ta) >> 7; }\n"
    "    else if (SS(S_TFX) == 1) { r = tr; g = tg; b = tb; if (SS(S_TCC) != 0) a = ta; }\n"
    "    else if (SS(S_TFX) == 2) { r = ((r * tr) >> 7) + a; g = ((g * tg) >> 7) + a; b = ((b * tb) >> 7) + a; if (SS(S_TCC) != 0) a = a + ta; }\n"
    "    else { r = ((r * tr) >> 7) + a; g = ((g * tg) >> 7) + a; b = ((b * tb) >> 7) + a; if (SS(S_TCC) != 0) a = ta; }\n"
    "  }\n"
    "  r = clamp(r, 0, 255); g = clamp(g, 0, 255); b = clamp(b, 0, 255); a = clamp(a, 0, 255);\n"
    "  int apass = u_apass == 2 ? 2 : SS(S_ATEN);\n"
    "  if (apass != 0) {\n"
    "    int ref = SS(S_AREF); bool pass;\n"
    "    switch (SS(S_ATST)) {\n"
    "    case 0: pass = false; break; case 1: pass = true; break;\n"
    "    case 2: pass = a < ref; break; case 3: pass = a <= ref; break; case 4: pass = a == ref; break;\n"
    "    case 5: pass = a >= ref; break; case 6: pass = a > ref; break; default: pass = a != ref; break;\n"
    "    }\n"
    "    if (apass == 1 && !pass) discard;\n"
    "    if (apass == 2 && pass) discard;\n"
    "  }\n"
    "  if (SS(S_FGE) != 0) { int f = int(v_fog);\n"
    "    r = (f * r + (255 - f) * SS(S_FOGR)) >> 8; g = (f * g + (255 - f) * SS(S_FOGG)) >> 8; b = (f * b + (255 - f) * SS(S_FOGB)) >> 8; }\n"
    /* draws that need the destination (blend by Ad, FBMSK bits, DATE, ...):
     * draw_pixel exactly, one primitive per texture barrier, GL blending off */
    "  if (SS(S_FETCH) != 0) {\n"
    "    uint dst = packUnorm4x8(texelFetch(dtex, ivec2(gl_FragCoord.xy), 0));\n"
    "    if (SS(S_DATE) != 0 && int(dst >> 31) != SS(S_DATM)) discard;\n"
    "    if (SS(S_BLEND) != 0 && !(SS(S_PABE) != 0 && a < 128)) {\n"
    "      int cv = SS(S_CSEL) == 0 ? a : SS(S_CSEL) == 1 ? int(dst >> 24) : SS(S_FIX);\n"
    "      ivec3 cs = ivec3(r, g, b), cd = ivec3(int(dst & 255u), int((dst >> 8) & 255u), int((dst >> 16) & 255u)), z0 = ivec3(0);\n"
    "      ivec3 A = SS(S_BA) == 0 ? cs : SS(S_BA) == 1 ? cd : z0, B = SS(S_BB) == 0 ? cs : SS(S_BB) == 1 ? cd : z0;\n"
    "      ivec3 D = SS(S_BD) == 0 ? cs : SS(S_BD) == 1 ? cd : z0, o = (((A - B) * cv) >> 7) + D;\n"
    "      r = o.x; g = o.y; b = o.z;\n"
    "    }\n"
    "    if (hdcov < 1.0) {\n"
    "      ivec3 cd2 = ivec3(int(dst & 255u), int((dst >> 8) & 255u), int((dst >> 16) & 255u));\n"
    "      r = cd2.x + int(float(r - cd2.x) * hdcov); g = cd2.y + int(float(g - cd2.y) * hdcov); b = cd2.z + int(float(b - cd2.z) * hdcov);\n"
    "    }\n"
    "    if (SS(S_CLAMP) != 0) { r = clamp(r, 0, 255); g = clamp(g, 0, 255); b = clamp(b, 0, 255); }\n"
    "    else { r &= 255; g &= 255; b &= 255; }\n"
    "    if (SS(S_FBA) != 0) a |= 0x80;\n"
    "    uint ov = uint(r) | uint(g) << 8 | uint(b) << 16 | uint(a & 255) << 24, m = uint(SS(S_FBMSK));\n"
    "    o0 = unpackUnorm4x8((ov & ~m) | (dst & m));\n"
    "    o1 = vec4(0.0);\n"
    "#ifdef FRAGDEPTH\n"
    "    gl_FragDepth = v_zm;\n"
    "#endif\n"
    "    return;\n"
    "  }\n"
    "  float k = 0.0;\n"
    "  if (SS(S_BLEND) != 0) {\n"
    "    int cv = SS(S_CSEL) == 0 ? a : SS(S_CSEL) == 2 ? SS(S_FIX) : 128;\n"
    "    if (SS(S_PABE) != 0 && a < 128) k = SS(S_FMODE) == 2 ? 0.0 : 1.0;\n"
    "    else {\n"
    "      int ca = SS(S_CA), dsx = SS(S_DS);\n"
    "      r = ((ca * r * cv) >> 7) + dsx * r; g = ((ca * g * cv) >> 7) + dsx * g; b = ((ca * b * cv) >> 7) + dsx * b;\n"
    "      if (SS(S_SNEG) != 0) { r = -r; g = -g; b = -b; }\n"
    "      k = float(min(cv, 255)) / 128.0;\n"
    "    }\n"
    "  }\n"
    "  if (SS(S_FBA) != 0) a |= 0x80;\n"
    "  if (SS(S_AMSB) != 0) a = (a & 0x7F) | ((SS(S_AMSB) - 1) << 7);\n"
    "  r = clamp(r, 0, 255); g = clamp(g, 0, 255); b = clamp(b, 0, 255);\n"
    "  if (SS(S_CT16) != 0) { r &= 0xF8; g &= 0xF8; b &= 0xF8; a &= 0x80; }\n"
    "  o0 = vec4(float(r), float(g), float(b), float(a & 255)) / 255.0;\n"
    /* the destination factor (dual source): most modes share ADD/ONE/ONE_MINUS_SRC1 */
    "  int ko = SS(S_BLEND) == 0 ? 0 : SS(S_KOUT);\n"
    "  o1 = vec4(ko == 0 ? 1.0 : ko == 1 ? 0.0 : ko == 2 ? k : 1.0 - k);\n"
    "  if (hdcov < 1.0) { o0.rgb *= hdcov; o1.rgb *= hdcov; }\n"
    "#ifdef FRAGDEPTH\n"
    "  gl_FragDepth = v_zm;\n"
    "#endif\n"
    "}\n";

/* full-screen triangle for target reloads */
static const char *glsl_vs_full =
    "void main() { vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2)); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";

/* target <- local memory. r[]: bp bw psm zbits */
static const char *glsl_fs_reload =
    "uniform uint r[4];\n"
    "layout(location = 0) out vec4 o0;\n"
    "void main() {\n"
    "  uint v = read_raw(r[0], r[1], r[2], int(gl_FragCoord.x) / GSCALE, int(gl_FragCoord.y) / GSCALE);\n"
    "#ifdef DEPTH\n"
    "  gl_FragDepth = r[3] == 32u ? float(v) / 4294967296.0 : float(v & (r[3] == 16u ? 0xFFFFu : 0xFFFFFFu)) / 16777216.0;\n"
    "  o0 = vec4(0.0);\n"
    "#else\n"
    "  o0 = unpackUnorm4x8((r[2] == 0x02u || r[2] == 0x0Au) ? c16to32(v) : v);\n"
    "#endif\n"
    "}\n";

/* target <- a full-screen replacement picture (pc_fbimg.c), drawn over the
 * reload. rc: its rectangle in GS pixels; ra.x: the game's alpha (0..1) */
static const char *glsl_fs_fbimg =
    "layout(binding = 0) uniform sampler2D hd;\n"
    "uniform vec4 rc, ra;\n"
    "layout(location = 0) out vec4 o0;\n"
    "void main() {\n"
    "  vec2 uv = (gl_FragCoord.xy / float(GSCALE) - rc.xy) / rc.zw;\n"
    "  if (uv.x < 0.0 || uv.y < 0.0 || uv.x >= 1.0 || uv.y >= 1.0) discard;\n"
    "  o0 = vec4(texture(hd, uv).rgb, ra.x);\n"
    "}\n";

/* local memory <- target. u[]: bp bw psm w h depth zbits */
static const char *glsl_resolve =
    "layout(binding = 0) uniform sampler2D rtex;\n"
    "void main() {\n"
    "  uint i = gid(), w = u[3];\n"
    "  if (i >= w * u[4]) return;\n"
    "  int x = int(i % w), y = int(i / w);\n"
    "  vec4 c = texelFetch(rtex, ivec2(x * GSCALE + GSCALE / 2, y * GSCALE + GSCALE / 2), 0);\n"
    "  uint v;\n"
    "  if (u[5] != 0u) v = u[6] == 32u ? (c.r >= 1.0 ? 0xFFFFFFFFu : uint(c.r * 4294967296.0)) : uint(c.r * 16777216.0 + 0.5);\n"
    "  else { v = packUnorm4x8(c); if (u[2] == 0x02u || u[2] == 0x0Au) v = c32to16(v); }\n"
    "  write_raw(u[0], u[1], u[2], x, y, v);\n"
    "}\n";

typedef struct {
    float x, y;
    uint32_t z;
    float r, g, b, a, fog, s, t, q, u, v;
    uint32_t sid;               /* state record (gl_submit) */
} GlVert;

typedef struct {
    int used, depth;
    uint32_t bp, bw, psm;
    int w, h;
    GLuint tex;
    int stale, owns;            /* memory newer / target newer */
    uint32_t p0, p1;
    int amsb;                   /* alpha bit 7 of the whole buffer: -1 unknown */
    int drawn;                  /* since the last comparison */
    unsigned int lru;
} GlTarget;

#define GL_MAXT 48
#define GL_MAXV (1 << 19)        /* vertices between submits */
#define GL_MAXB 16384           /* batches between submits */
static GlTarget tg[GL_MAXT];
static int16_t pg_owner[NPAGES];
static unsigned int gl_lru;

typedef struct {
    DrawState st;               /* c = NULL */
    int prim, ct, zt, zmode, amsb;
    int rself;                  /* upscaled: samples a snapshot of its own target (gl_rself) */
    unsigned int clut_row;
    int clut16;
    int hd;                     /* HD replacement (pc_gs_hdtex.inc): hd_cache entry + 1 */
} GlKey;

static GlKey bk;                /* the batch being collected (gl_open) */
static GlVert gl_v[GL_MAXV];
static int gl_nv, gl_bstart, gl_open;
/* Batches recorded since the last submit: GL sees them all at once (one
 * vertex upload, state set only where it changes) at gl_submit, which runs
 * before anything that changes local memory or reads a target. */
typedef struct {
    GlKey key;
    int first, count;
} GlBatch;
static GlBatch *gl_b;
static int gl_nb;
static GLuint gl_vao, gl_vbo, gl_fbo, gl_fbo_reload;
static GLuint gl_pdraw[2], gl_preload[2];       /* [1]: FRAGDEPTH / DEPTH */
/* A replacement picture (pc_fbimg.c) uploaded into a frame buffer: drawn at
 * full resolution by the next reload of the target holding it, then
 * forgotten (GS memory has it at 1x for anything later). */
static GLuint gl_pfbimg, gl_fbimg_tex;
static GLint gl_fbimg_lrc, gl_fbimg_lra;
static unsigned int gl_fbimg_serial;
static struct {
    int active;
    uint32_t bp, bw, p0, p1;
    float rc[4], alpha;
} gl_fbo_img;
static GLint gl_sloc[2], gl_rloc[2];
static int gl_clut16;           /* clut_is16 of the current CLUT row */
static int gl_clipctl;

/* counted approximations and gaps (gsreplay prints them) */
#define UNSUP(X) X(U_BLEND_AD, "blend C=Ad") X(U_BLEND_1K, "blend Cd*(1+k)") X(U_PABE, "PABE") \
    X(U_COLCLAMP, "COLCLAMP=0") X(U_DATE, "DATE") X(U_FBMSK, "FBMSK bits") X(U_ZMIXED, "Z above range on some vertices") \
    X(U_Z32, "Z32 buffer") X(U_LINE, "lines") X(U_POINT, "points") X(U_CT16, "16-bit frame") X(U_FBW0, "FBW 0") \
    X(U_AMSB, "alpha MSB unknown") X(U_WIDE, "drawn beyond FBW") X(U_EVICT, "target evicted")
#define UENUM(n, s) n,
enum { UNSUP(UENUM) U_COUNT };
#undef UENUM
#define UNAME(n, s) s,
static const char *const gsgl_unsup_name[U_COUNT] = { UNSUP(UNAME) };
#undef UNAME
unsigned int gsgl_unsup[U_COUNT];
unsigned int gsgl_dstat[8];     /* batches, resolves, reloads, targets created */

static void gl_flush(void);
static void gl_submit(void);
static void gl_clut_dispatch(void);
static int gl_state_valid;      /* the GL state cache in gl_emit matches GL */
#include "pc_gs_hdtex.inc"

static uint32_t gl_zbits(uint32_t psm)
{
    return psm == PSMZ32 ? 32 : (psm == PSMZ16 || psm == PSMZ16S) ? 16 : 24;
}

/* target -> local memory */
static void gl_resolve(int i)
{
    GlTarget *t = &tg[i];
    uint32_t u[7], p;

    if (!t->owns)
        return;
    gl_submit();
    u[0] = t->bp; u[1] = t->bw; u[2] = t->psm; u[3] = (uint32_t)t->w; u[4] = (uint32_t)t->h;
    u[5] = (uint32_t)t->depth; u[6] = gl_zbits(t->psm);
    GL(glActiveTexture)(GL_TEXTURE0);
    GL(glBindTexture)(GL_TEXTURE_2D, t->tex);
    gl_run(P_RESOLVE, u, 7, (uint32_t)(t->w * t->h));
    GL(glBindTexture)(GL_TEXTURE_2D, 0);
    for (p = t->p0; p <= t->p1; p++)
        if (pg_owner[p] == i)
            pg_owner[p] = -1;
    t->owns = 0;
    gsgl_dstat[1]++;
}

/* local memory -> target */
static void gl_reload(int i)
{
    GlTarget *t = &tg[i];
    uint32_t r[4] = { t->bp, t->bw, t->psm, gl_zbits(t->psm) };
    int d = t->depth;

    gl_submit();
    gl_state_valid = 0;
    GL(glBindFramebuffer)(GL_FRAMEBUFFER, gl_fbo_reload);
    GL(glFramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, d ? 0 : t->tex, 0);
    GL(glFramebufferTexture2D)(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, d ? t->tex : 0, 0);
    GL(glDrawBuffer)(d ? GL_NONE : GL_COLOR_ATTACHMENT0);
    GL(glViewport)(0, 0, t->w * gl_scale, t->h * gl_scale);
    GL(glDisable)(GL_SCISSOR_TEST);
    GL(glDisable)(GL_BLEND);
    GL(glColorMask)(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (d) {
        GL(glEnable)(GL_DEPTH_TEST);
        GL(glDepthFunc)(GL_ALWAYS);
        GL(glDepthMask)(GL_TRUE);
    } else {
        GL(glDisable)(GL_DEPTH_TEST);
    }
    GL(glUseProgram)(gl_preload[d]);
    GL(glUniform1uiv)(gl_rloc[d], 4, r);
    GL(glDrawArrays)(GL_TRIANGLES, 0, 3);
    if (gl_fbo_img.active && !d && t->bp == gl_fbo_img.bp && t->bw == gl_fbo_img.bw &&
        (t->psm == PSMCT32 || t->psm == PSMCT24)) {
        float ra[4] = { gl_fbo_img.alpha, 0, 0, 0 };

        GL(glUseProgram)(gl_pfbimg);
        GL(glUniform4fv)(gl_fbimg_lrc, 1, gl_fbo_img.rc);
        GL(glUniform4fv)(gl_fbimg_lra, 1, ra);
        GL(glActiveTexture)(GL_TEXTURE0);
        GL(glBindTexture)(GL_TEXTURE_2D, gl_fbimg_tex);
        GL(glDrawArrays)(GL_TRIANGLES, 0, 3);
        GL(glBindTexture)(GL_TEXTURE_2D, 0);
        gl_fbo_img.active = 0;
    }
    t->stale = 0;
    gsgl_dstat[2]++;
}

/* Pages p0..p1 are about to be read from local memory. */
static void gl_mem_read(uint32_t p0, uint32_t p1)
{
    uint32_t p;

    for (p = p0; p <= p1 && p < NPAGES; p++)
        if (pg_owner[p] >= 0)
            gl_resolve(pg_owner[p]);
}

/* Pages p0..p1 of local memory are about to be written (uploads, copies). */
static void gl_mem_write(uint32_t p0, uint32_t p1)
{
    int i;

    gl_submit();
    gl_mem_read(p0, p1);
    if (gl_fbo_img.active && gl_fbo_img.p0 <= p1 && p0 <= gl_fbo_img.p1)
        gl_fbo_img.active = 0;
    for (i = 0; i < GL_MAXT; i++)
        if (tg[i].used && tg[i].p0 <= p1 && p0 <= tg[i].p1)
            tg[i].stale = 1;
}

static void gl_target_free(int i)
{
    GlTarget *t = &tg[i];

    gl_submit();
    gl_resolve(i);
    GL(glDeleteTextures)(1, &t->tex);
    memset(t, 0, sizeof(*t));
}

static int gl_target_get(uint32_t bp, uint32_t bw, uint32_t psm, int h, int depth)
{
    int i, fr = -1, old = -1, oldh = 0;
    GlTarget *t;

    for (i = 0; i < GL_MAXT; i++) {
        t = &tg[i];
        if (!t->used) {
            if (fr < 0)
                fr = i;
            continue;
        }
        if (t->bp == bp && t->bw == bw && t->psm == psm && t->depth == depth) {
            t->lru = ++gl_lru;
            if (t->h >= h)
                return i;
            oldh = t->h;
            old = i;
            break;
        }
    }
    if (old >= 0) {             /* taller now: a new texture, reloaded from memory */
        gl_target_free(old);
        fr = old;
        if (h < oldh)
            h = oldh;
    }
    if (fr < 0) {               /* evict the least recently used target outside the batch */
        unsigned int best = ~0u;

        for (i = 0; i < GL_MAXT; i++)
            if (tg[i].lru < best) {
                best = tg[i].lru;
                fr = i;
            }
        gl_target_free(fr);
        gsgl_unsup[U_EVICT]++;
    }
    t = &tg[fr];
    t->used = 1;
    t->depth = depth;
    t->bp = bp;
    t->bw = bw;
    t->psm = psm;
    t->w = (int)bw * 64;
    t->h = h;
    t->stale = 1;
    t->owns = 0;
    t->amsb = -1;
    t->lru = ++gl_lru;
    page_rows(bp, bw, psm, 0, h - 1, &t->p0, &t->p1);
    GL(glGenTextures)(1, &t->tex);
    GL(glBindTexture)(GL_TEXTURE_2D, t->tex);
    GL(glTexStorage2D)(GL_TEXTURE_2D, 1, depth ? GL_DEPTH_COMPONENT32F : GL_RGBA8, t->w * gl_scale, t->h * gl_scale);
    GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    GL(glBindTexture)(GL_TEXTURE_2D, 0);
    gsgl_dstat[3]++;
    if (getenv("XENO_PC_GL_LOG"))
        pc_log("gsgl: target %d: %s bp %u bw %u psm %02x %dx%d pages %u-%u", fr, depth ? "depth" : "colour", bp, bw, psm, t->w, t->h, t->p0, t->p1);
    return fr;
}

/* The target is about to be read by draws (a depth buffer tested, not written). */
static void gl_target_sync(int i)
{
    GlTarget *t = &tg[i];
    uint32_t p;

    for (p = t->p0; p <= t->p1; p++)
        if (pg_owner[p] >= 0 && pg_owner[p] != i)
            gl_resolve(pg_owner[p]);
    if (t->stale)
        gl_reload(i);
}

/* The target is about to be drawn into. */
static void gl_target_claim(int i)
{
    GlTarget *t = &tg[i];
    uint32_t p;
    int k;

    hdtex_target(i);

    gl_target_sync(i);
    for (k = 0; k < GL_MAXT; k++)
        if (k != i && tg[k].used && tg[k].p0 <= t->p1 && t->p0 <= tg[k].p1)
            tg[k].stale = 1;
    for (p = t->p0; p <= t->p1; p++) {
        pg_owner[p] = (int16_t)i;
        gl_drawn[p] = 1;
    }
    t->owns = 1;
}

/* Does the draw need the destination pixel in the shader (fixed-function
 * blending can't do it)? Such draws go one primitive per texture barrier. */
static int gl_needs_fetch(const DrawState *st)
{
    int b;

    if (!p_glTextureBarrier)
        return 0;
    if (st->date)
        return 1;
    if (st->abe && (st->a_c == 1 || !st->colclamp || st->pabe))
        return 1;
    if (st->abe && st->a_d == 1 && st->a_a == 1 && st->a_b != 1)
        return 1;                   /* Cd * (1 + k) */
    for (b = 0; b < (st->fpsm == PSMCT24 ? 24 : 32); b += 8) {
        uint32_t v = (st->fbmsk >> b) & 0xFF;

        if (v != 0 && v != 0xFF && !(b == 24 && v == 0x80))
            return 1;
    }
    return 0;
}

static void gl_blend_setup(const DrawState *st, int *sv, GLenum *eq, GLenum *sf, GLenum *df)
{
    int A = st->a_a, B = st->a_b, C = st->a_c, D = st->a_d;
    int cA = (A == 0) - (B == 0), dS = D == 0, cAd = (A == 1) - (B == 1), dD = D == 1;
    int fmode, sneg, fneg;
    static const GLenum dfac[5] = { GL_ZERO, GL_ONE, GL_SRC1_COLOR, GL_ONE_MINUS_SRC1_COLOR, GL_ONE };

    if (C == 1)
        gsgl_unsup[U_BLEND_AD]++;
    if (cAd == 0)
        fmode = dD;                         /* 0 or 1 */
    else if (cAd == 1)
        fmode = dD ? 4 : 2;                 /* 1 + k / k */
    else
        fmode = dD ? 3 : 2;                 /* 1 - k / -k */
    if (fmode == 4)
        gsgl_unsup[U_BLEND_1K]++;
    sneg = cA < 0 && !dS;
    fneg = cAd < 0 && !dD;
    sv[S_CA] = cA < 0 ? 1 : cA;             /* the magnitude when sneg */
    if (cA < 0 && dS)
        sv[S_CA] = -1;                      /* Cs * (1 - k) */
    sv[S_DS] = dS;
    sv[S_CSEL] = C > 2 ? 2 : C;
    sv[S_FIX] = (int)st->a_fix;
    sv[S_FMODE] = fmode;
    sv[S_SNEG] = 0;
    /* Cd's factor as 1 - o1 (ONE_MINUS_SRC1_COLOR) for every mode but the
     * subtracted Cd*k: blends that differ only in factors share GL state.
     * S_KOUT: o1 = 1 (Cd*0), 0 (Cd*1; 1+k is approximated so), k, 1 - k (Cd*k). */
    {
        static const int kout[5] = { 0, 1, 3, 2, 1 };

        sv[S_KOUT] = kout[fmode];
    }
    (void)dfac;
    if (!sneg && !fneg) {
        *eq = GL_FUNC_ADD; *sf = GL_ONE; *df = GL_ONE_MINUS_SRC1_COLOR;
    } else if (!sneg && fneg) {
        *eq = GL_FUNC_SUBTRACT; *sf = GL_ONE; *df = GL_SRC1_COLOR;
        sv[S_KOUT] = 2;
    } else if (sneg && !fneg) {
        *eq = GL_FUNC_REVERSE_SUBTRACT; *sf = GL_ONE; *df = GL_ONE_MINUS_SRC1_COLOR;
    } else {
        *eq = GL_FUNC_ADD; *sf = GL_ZERO; *df = GL_ZERO;
    }
}

/* GL state as gl_emit last set it */
static struct {
    int ct, zt, w, h, sc[4], depth, dfunc, dmask, blend, eq, sf, df, prog, apass;
    GLboolean cm[4];
} gs_;

static void gs_prog_dirty(void)
{
    gs_.prog = -1;
}

static void gl_set_cm(GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
    if (gs_.cm[0] != r || gs_.cm[1] != g || gs_.cm[2] != b || gs_.cm[3] != a) {
        GL(glColorMask)(r, g, b, a);
        gs_.cm[0] = r; gs_.cm[1] = g; gs_.cm[2] = b; gs_.cm[3] = a;
    }
}

static void gl_set_dmask(int m)
{
    if (gs_.dmask != m) {
        GL(glDepthMask)(m ? GL_TRUE : GL_FALSE);
        gs_.dmask = m;
    }
}

static void gl_set_apass(int fd, int a)
{
    if (gs_.apass != a) {
        GL(glUniform1i)(gl_sloc[fd], a);
        gs_.apass = a;
    }
}

/* A fetch draw reads the target it draws to: a barrier before each
 * primitive makes the previous one's pixels visible to it. */
static void gl_draw_range(GLenum prim, int first, int count, int fetch)
{
    int step, i;

    if (!fetch) {
        GL(glDrawArrays)(prim, first, count);
        return;
    }
    step = prim == GL_TRIANGLES ? 3 : prim == GL_LINES ? 2 : 1;
    for (i = 0; i + step <= count; i += step) {
        p_glTextureBarrier();
        GL(glDrawArrays)(prim, first + i, step);
    }
}

/* The fixed-function GL state of a batch: batches next to each other with
 * the same one (and a single pass, no destination reads) are one draw; what
 * differs between them is in the shader's per-vertex state record. */
typedef struct {
    int ct, zt, sc[4], dfunc, blend, eq, sf, df, fd, fetch, prim, rself;
    int pa, pb, apa, dma, dmb;
    int hdlo, hdhi;             /* HD replacement handle, with gl_hd_split (else 0) */
    GLboolean cma[4], cmb[4];
} GlFix;

static GlFix *gl_fix;
static int getenv_nomerge(void)
{
    static int v = -1;

    if (v < 0)
        v = getenv("XENO_PC_GL_NOMERGE") != NULL;
    return v;
}
static int (*gl_sv)[S_COUNT];       /* state records of this submit */
static int *gl_bsid;
static int gl_nsv;
static GLuint gl_sbuf;
static GLsizeiptr gl_sbuf_size;

/* a batch's state record and fixed-function state */
static void gl_prepare(const GlBatch *bt, int *sv, GlFix *f)
{
    const GlKey *k = &bt->key;
    const DrawState *st = &k->st;
    GlTarget *C = &tg[k->ct];
    int ate, rgb_only, Z = k->zt >= 0;
    GLenum eq = GL_FUNC_ADD, sf = GL_ONE, df = GL_ONE_MINUS_SRC1_COLOR;

    memset(sv, 0, sizeof(int) * S_COUNT);
    memset(f, 0, sizeof(*f));
    f->ct = k->ct;
    f->zt = k->zt;
    f->prim = (int)k->prim;
    f->rself = k->rself;
    f->sc[0] = st->scx0; f->sc[1] = st->scy0; f->sc[2] = st->scx1 - st->scx0 + 1; f->sc[3] = st->scy1 - st->scy0 + 1;
    if (Z)
        f->dfunc = k->zmode || st->ztst == 1 ? GL_ALWAYS : st->ztst == 2 ? GL_GEQUAL : GL_GREATER;
    sv[S_TW] = C->w;
    sv[S_TH] = C->h;
    sv[S_ZBITS] = (int)gl_zbits(st->zpsm);
    sv[S_ZMODE] = k->zmode;
    sv[S_TME] = st->tme;
    sv[S_FST] = st->fst;
    sv[S_IIP] = st->iip;
    sv[S_FGE] = st->fge;
    if (st->tme) {
        sv[S_TFX] = (int)st->tfx;
        sv[S_TCC] = (int)st->tcc;
        sv[S_TBP] = (int)st->tbp;
        sv[S_TBW] = (int)st->tbw;
        sv[S_TPSM] = (int)st->tpsm;
        sv[S_TWID] = st->tw;
        sv[S_THEI] = st->th;
        sv[S_WMS] = (int)st->wms;
        sv[S_WMT] = (int)st->wmt;
        sv[S_MINU] = st->minu;
        sv[S_MAXU] = st->maxu;
        sv[S_MINV] = st->minv;
        sv[S_MAXV] = st->maxv;
        sv[S_LINEAR] = st->linear;
        sv[S_TA0] = (int)st->ta0;
        sv[S_TA1] = (int)st->ta1;
        sv[S_AEM] = (int)st->aem;
        sv[S_CSA] = (int)st->csa;
        sv[S_CLUTROW] = (int)k->clut_row;
        sv[S_CLUT16] = k->clut16;
        sv[S_RSELF] = k->rself;
        hdtex_fill(sv, k->hd);
        if (gl_hd_split && sv[S_HD]) {
            f->hdlo = sv[S_HDLO];
            f->hdhi = sv[S_HDHI];
        }
    }
    if (st->fge) {
        sv[S_FOGR] = (int)BITS(st->fogcol, 0, 8);
        sv[S_FOGG] = (int)BITS(st->fogcol, 8, 8);
        sv[S_FOGB] = (int)BITS(st->fogcol, 16, 8);
    }
    sv[S_ATST] = st->atst;
    sv[S_AREF] = st->aref;
    sv[S_PABE] = st->pabe;
    sv[S_FBA] = (int)BITS(st->cx.fba, 0, 1);
    sv[S_AMSB] = k->amsb;
    sv[S_CT16] = st->fpsm == PSMCT16 || st->fpsm == PSMCT16S;
    sv[S_BLEND] = st->abe;
    f->fetch = gl_needs_fetch(st);
    if (f->fetch) {
        sv[S_FETCH] = 1;
        sv[S_BA] = st->a_a > 2 ? 2 : st->a_a;
        sv[S_BB] = st->a_b > 2 ? 2 : st->a_b;
        sv[S_BD] = st->a_d > 2 ? 2 : st->a_d;
        sv[S_CSEL] = st->a_c > 2 ? 2 : st->a_c;
        sv[S_FIX] = (int)st->a_fix;
        sv[S_CLAMP] = st->colclamp;
        sv[S_FBMSK] = (int)st->fbmsk;
        sv[S_DATE] = st->date;
        sv[S_DATM] = st->datm;
        sv[S_AMSB] = 0;
    } else if (st->abe) {
        gl_blend_setup(st, sv, &eq, &sf, &df);
    }
    /* blending stays on (o1 = 1 when ABE is off: Cs*1 + Cd*0 is exact) */
    f->blend = !f->fetch;
    f->eq = (int)eq; f->sf = (int)sf; f->df = (int)df;
    /* colour mask: whole bytes of FBMSK; 0x80000000 is done in the shader */
    f->cma[0] = (st->fbmsk & 0xFF) != 0xFF;
    f->cma[1] = ((st->fbmsk >> 8) & 0xFF) != 0xFF;
    f->cma[2] = ((st->fbmsk >> 16) & 0xFF) != 0xFF;
    f->cma[3] = (st->fbmsk >> 24) != 0xFF && st->fpsm != PSMCT24 && st->fpsm != PSMZ24;
    ate = st->ate && st->atst != 1;
    rgb_only = ate && st->afail == 3;
    if (rgb_only)
        f->cma[3] = GL_FALSE;   /* draw_pixel keeps the destination alpha on every pixel */
    f->fd = k->zmode && Z && !st->zmsk;
    /* pass A: what passes the alpha test (everything without one) */
    f->pa = !(ate && st->atst == 0);
    f->apa = 0;
    sv[S_ATEN] = ate;           /* pass A tests alpha in the shader (state record) */
    f->dma = Z && !st->zmsk;
    /* pass B: what fails it, with AFAIL's masks */
    f->pb = ate && st->afail != 0;
    if (f->pb) {
        if (st->afail == 2)
            memset(f->cmb, 0, sizeof(f->cmb));
        else
            memcpy(f->cmb, f->cma, sizeof(f->cmb));
        f->dmb = Z && st->afail == 2 && !st->zmsk;
    }
}

/* fixed-function state for a run of batches, then its passes */
static void gl_emit(const GlFix *f, int first, int count)
{
    GlTarget *C = &tg[f->ct], *Z = f->zt >= 0 ? &tg[f->zt] : NULL;

    if (!gl_state_valid) {
        memset(&gs_, 0xFF, sizeof(gs_));
        GL(glBindFramebuffer)(GL_FRAMEBUFFER, gl_fbo);
        GL(glDrawBuffer)(GL_COLOR_ATTACHMENT0);
        GL(glEnable)(GL_SCISSOR_TEST);
        GL(glBindVertexArray)(gl_vao);
        GL(glBindBufferBase)(GL_SHADER_STORAGE_BUFFER, 6, gl_sbuf);
        gl_state_valid = 1;
    }
    if (gs_.ct != f->ct || gs_.zt != f->zt) {
        if (gs_.ct != f->ct)
            GL(glFramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, C->tex, 0);
        if (gs_.zt != f->zt)
            GL(glFramebufferTexture2D)(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, Z ? Z->tex : 0, 0);
        gs_.ct = f->ct;
        gs_.zt = f->zt;
    }
    if (gs_.w != C->w || gs_.h != C->h) {
        GL(glViewport)(0, 0, C->w * gl_scale, C->h * gl_scale);
        gs_.w = C->w;
        gs_.h = C->h;
    }
    if (memcmp(f->sc, gs_.sc, sizeof(f->sc))) {
        GL(glScissor)(f->sc[0] * gl_scale, f->sc[1] * gl_scale, f->sc[2] * gl_scale, f->sc[3] * gl_scale);
        memcpy(gs_.sc, f->sc, sizeof(f->sc));
    }
    if (gs_.depth != (Z != NULL)) {
        if (Z)
            GL(glEnable)(GL_DEPTH_TEST);
        else
            GL(glDisable)(GL_DEPTH_TEST);
        gs_.depth = Z != NULL;
    }
    if (Z && gs_.dfunc != f->dfunc) {
        GL(glDepthFunc)(f->dfunc);
        gs_.dfunc = f->dfunc;
    }
    if (gs_.blend != f->blend) {
        if (f->blend)
            GL(glEnable)(GL_BLEND);
        else
            GL(glDisable)(GL_BLEND);
        gs_.blend = f->blend;
    }
    if (f->blend && (gs_.eq != f->eq || gs_.sf != f->sf || gs_.df != f->df)) {
        GL(glBlendEquationSeparate)(f->eq, GL_FUNC_ADD);
        GL(glBlendFuncSeparate)(f->sf, f->df, GL_ONE, GL_ZERO);
        gs_.eq = f->eq; gs_.sf = f->sf; gs_.df = f->df;
    }
    if (gs_.prog != (int)gl_pdraw[f->fd]) {
        GL(glUseProgram)(gl_pdraw[f->fd]);
        gs_.prog = (int)gl_pdraw[f->fd];
        gs_.apass = -1;
    }
    if (f->fetch) {
        GL(glActiveTexture)(GL_TEXTURE1);
        GL(glBindTexture)(GL_TEXTURE_2D, C->tex);
        GL(glActiveTexture)(GL_TEXTURE0);
    }
    if (f->pa) {
        gl_set_apass(f->fd, f->apa);
        gl_set_cm(f->cma[0], f->cma[1], f->cma[2], f->cma[3]);
        if (Z)
            gl_set_dmask(f->dma);
        gl_draw_range((GLenum)f->prim, first, count, f->fetch);
    }
    if (f->pb) {
        gl_set_apass(f->fd, 2);
        gl_set_cm(f->cmb[0], f->cmb[1], f->cmb[2], f->cmb[3]);
        if (Z)
            gl_set_dmask(f->dmb);
        gl_draw_range((GLenum)f->prim, first, count, f->fetch);
    }
    if (f->fetch) {
        GL(glActiveTexture)(GL_TEXTURE1);
        GL(glBindTexture)(GL_TEXTURE_2D, 0);
        GL(glActiveTexture)(GL_TEXTURE0);
        gsgl_dstat[4]++;
    }
    gsgl_dstat[0]++;
}

/* closes the batch being collected (records it; GL sees it at gl_submit) */
static void gl_rself_flush_copy(void);
static void gl_flush(void)
{
    if (!gl_open)
        return;
    gl_rself_flush_copy();
    gl_open = 0;
    if (gl_nv == gl_bstart)
        return;
    gl_b[gl_nb].key = bk;
    gl_b[gl_nb].first = gl_bstart;
    gl_b[gl_nb].count = gl_nv - gl_bstart;
    gl_nb++;
    gl_bstart = gl_nv;
}

static int gl_mergeable(const GlFix *f)
{
    return f->pa && !f->pb && !f->fetch;
}

/* everything recorded goes to GL: CLUT loads first, then the draws */
static void gl_submit(void)
{
    int i, j, v;

    gl_flush();
    gl_clut_dispatch();
    if (!gl_nb)
        return;
    /* state records (the last few are checked: games alternate two states) */
    gl_nsv = 0;
    for (i = 0; i < gl_nb; i++) {
        int sv[S_COUNT], id = -1, c;

        gl_prepare(&gl_b[i], sv, &gl_fix[i]);
        /* A Z-masked pass over exactly the vertices (x, y, z) of the pass
         * before it, which wrote Z on every pixel it covers (no alpha test,
         * no destination test): it passes the depth test only where the
         * buffer holds its own Z, so writing Z would change nothing. Let it
         * write, and the two passes can be one draw. */
        if (i > 0 && !gl_fix[i].dma && gl_fix[i].zt >= 0 && gl_fix[i - 1].dma &&
            !gl_sv[gl_bsid[i - 1]][S_ATEN] && !gl_fix[i - 1].fetch &&
            gl_fix[i].zt == gl_fix[i - 1].zt && gl_fix[i].dfunc == gl_fix[i - 1].dfunc &&
            gl_fix[i].fd == gl_fix[i - 1].fd && gl_fix[i].prim == gl_fix[i - 1].prim &&
            gl_b[i].count == gl_b[i - 1].count && !gl_fix[i].pb && !gl_fix[i - 1].pb) {
            const GlVert *a = &gl_v[gl_b[i].first], *b = &gl_v[gl_b[i - 1].first];
            int n = gl_b[i].count;

            for (v = 0; v < n; v++)
                if (a[v].x != b[v].x || a[v].y != b[v].y || a[v].z != b[v].z)
                    break;
            if (v == n)
                gl_fix[i].dma = 1;
        }
        for (c = gl_nsv - 1; c >= 0 && c >= gl_nsv - 4; c--)
            if (!memcmp(gl_sv[c], sv, sizeof(sv))) {
                id = c;
                break;
            }
        if (id < 0) {
            id = gl_nsv++;
            memcpy(gl_sv[id], sv, sizeof(sv));
        }
        gl_bsid[i] = id;
        for (v = gl_b[i].first; v < gl_b[i].first + gl_b[i].count; v++)
            gl_v[v].sid = (uint32_t)id;
    }
    GL(glBindBuffer)(GL_SHADER_STORAGE_BUFFER, gl_sbuf);
    if (gl_sbuf_size < (GLsizeiptr)gl_nsv * (GLsizeiptr)sizeof(gl_sv[0])) {
        gl_sbuf_size = (GLsizeiptr)GL_MAXB * (GLsizeiptr)sizeof(gl_sv[0]);
        GL(glBufferData)(GL_SHADER_STORAGE_BUFFER, gl_sbuf_size, NULL, GL_STREAM_DRAW);
    }
    GL(glBufferSubData)(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)gl_nsv * (GLsizeiptr)sizeof(gl_sv[0]), gl_sv);
    GL(glBindBufferBase)(GL_SHADER_STORAGE_BUFFER, 6, gl_sbuf);
    GL(glBindBuffer)(GL_ARRAY_BUFFER, gl_vbo);
    GL(glBufferData)(GL_ARRAY_BUFFER, (GLsizeiptr)gl_nv * sizeof(GlVert), gl_v, GL_STREAM_DRAW);
    for (i = 0; i < gl_nb; i = j) {
        j = i + 1;
        if (gl_mergeable(&gl_fix[i]) && !getenv_nomerge())
            while (j < gl_nb && gl_mergeable(&gl_fix[j]) && !memcmp(&gl_fix[j], &gl_fix[i], sizeof(GlFix)))
                j++;
        gl_emit(&gl_fix[i], gl_b[i].first, gl_b[j - 1].first + gl_b[j - 1].count - gl_b[i].first);
    }
    gl_nb = 0;
    gl_nv = 0;
    gl_bstart = 0;
}

static void gl_vert(const GsVertex *p, const GsVertex *attr, float u, float v, float s, float t)
{
    GlVert *o = &gl_v[gl_nv++];

    o->x = p->x;
    o->y = p->y;
    o->z = attr->z <= 0 ? 0 : attr->z >= 4294967295.0 ? 0xFFFFFFFFu : (uint32_t)attr->z;
    o->r = attr->r; o->g = attr->g; o->b = attr->b; o->a = attr->a;
    o->fog = attr->f;
    o->s = s; o->t = t; o->q = attr->q;
    o->u = u; o->v = v;
}

/* Debugging (gs_gl == 2, XENO_PC_GL_WATCH=x,y,fbp,present): before every draw
 * of that present, the pixel in both GSes; logs each draw after which
 * either changed (the software GS draws after this hook). */
unsigned int gsgl_present_no;
void gsgl_read_rect32(uint32_t bp, uint32_t bw, uint32_t psm, int x0, int y0, int w, int h, uint32_t *out);
static void gl_watch(const GsCmd *cmd)
{
    static int init, wx, wy, wfbp = -1, wpres, wdepth;
    static uint32_t lsw, lgl;
    static const GsCmd *last;
    static GsCmd lastc;
    uint32_t sw, glv;
    int i;

    if (!init) {
        init = 1;
        if (getenv("XENO_PC_GL_WATCH"))
            sscanf(getenv("XENO_PC_GL_WATCH"), "%d,%d,%d,%d,%d", &wx, &wy, &wfbp, &wpres, &wdepth);
    }
    if (wfbp < 0 || gs_gl != 2 || gsgl_present_no < (unsigned)wpres || gsgl_present_no > (unsigned)wpres + 3)
        return;
    for (i = 0; i < GL_MAXT; i++)
        if (tg[i].used && tg[i].depth == wdepth && tg[i].bp == (uint32_t)wfbp)
            break;
    if (i == GL_MAXT)
        return;
    sw = gs_read_pixel32(tg[i].bp, tg[i].bw, tg[i].psm, wx, wy);
    gsgl_read_rect32(tg[i].bp, tg[i].bw, tg[i].psm, wx, wy, 1, 1, &glv);
    glv &= 0xFFFFFFFFu;
    if (!last)
        pc_log("watch: start sw %08x gl %06x", sw, glv & 0xFFFFFF);
    if (last && (sw != lsw || (glv & 0xFFFFFF) != (lgl & 0xFFFFFF))) {
        const DrawState *st = &lastc.st;
        pc_log("watch: after draw t%d tme %d tpsm %x abe %d (%u%u%u%u fix %u) ate %d/%d/%d/%d zte %d/%d zmsk %d msk %08x tfx %u tcc %u fba %d iip %d | v0 (%.1f,%.1f z%.0f) rgba %.0f %.0f %.0f %.0f v1 (%.1f,%.1f) | sw %08x gl %06x",
               lastc.type, st->tme, st->tpsm, st->abe, st->a_a, st->a_b, st->a_c, st->a_d, st->a_fix, st->ate, st->atst, st->aref, st->afail,
               st->zte, st->ztst, st->zmsk, st->fbmsk, st->tfx, st->tcc, (int)BITS(st->cx.fba, 0, 1), st->iip,
               lastc.v[0].x, lastc.v[0].y, lastc.v[0].z, lastc.v[0].r, lastc.v[0].g, lastc.v[0].b, lastc.v[0].a, lastc.v[1].x, lastc.v[1].y, sw, glv & 0xFFFFFF);
        if (st->tme) {
            pc_log("watch:   tex0 %016llx clut %08x texa ta0 %u ta1 %u aem %u | uv/st v0 %.2f %.2f %.4f %.4f q %.4f fst %d",
                   (unsigned long long)st->cx.tex0, (unsigned)r_texclut, st->ta0, st->ta1, st->aem,
                   lastc.v[0].u, lastc.v[0].v, lastc.v[0].s, lastc.v[0].t, lastc.v[0].q, st->fst);
            pc_log("watch:   v1 st %.4f %.4f q %.4f  v2 (%.1f,%.1f) st %.4f %.4f q %.4f", lastc.v[1].s, lastc.v[1].t, lastc.v[1].q, lastc.v[2].x, lastc.v[2].y, lastc.v[2].s, lastc.v[2].t, lastc.v[2].q);
        }
    }
    lsw = sw;
    lgl = glv;
    last = cmd;
    lastc = *cmd;
}

/* gsgl_draw, upscaled: the part of target i the primitive's texture
 * coordinates reach (plus a texel), copied to gl_rself (texture unit 2). */
static GLuint gl_rself;
static int gl_rself_w, gl_rself_h;
/* The part of target i (1x texels = pixels: same base and width) that the
 * primitive's texture coordinates reach, plus a texel. 0: nothing. */
static int gl_rself_box(int i, const GsCmd *cmd, int *bx0, int *by0, int *bx1, int *by1)
{
    const GlTarget *t = &tg[i];
    const DrawState *st = &cmd->st;
    int n = cmd->type == 0 ? 1 : (cmd->type == 1 || cmd->type == 6) ? 2 : 3, k;
    float u0 = 1e30f, v0 = 1e30f, u1 = -1e30f, v1 = -1e30f;
    int x0, y0, x1, y1, whole = 0;

    for (k = 0; k < n; k++) {
        const GsVertex *v = &cmd->v[k];
        float q = v->q != 0 ? v->q : 1e-30f;
        float u = st->fst ? v->u : v->s / q * st->tw, w = st->fst ? v->v : v->t / q * st->th;

        /* Q at or below 0 on a vertex: the projected coordinates inside the
         * triangle are not between the corners' (rare thick lines in Shion's
         * shadow): copy all of it */
        if (!st->fst && !(v->q > 0))
            whole = 1;

        if (u < u0) u0 = u;
        if (u > u1) u1 = u;
        if (w < v0) v0 = w;
        if (w > v1) v1 = w;
    }
    /* the sampler's clamp (REGION_CLAMP pulls far-off coordinates in: the
     * drop shadow's first strips have a Q left from before) */
    if (st->wms == 1) {
        u0 = fminf(fmaxf(u0, 0), st->tw - 1); u1 = fminf(fmaxf(u1, 0), st->tw - 1);
    } else if (st->wms == 2) {
        u0 = fminf(fmaxf(u0, st->minu), st->maxu); u1 = fminf(fmaxf(u1, st->minu), st->maxu);
    }
    if (st->wmt == 1) {
        v0 = fminf(fmaxf(v0, 0), st->th - 1); v1 = fminf(fmaxf(v1, 0), st->th - 1);
    } else if (st->wmt == 2) {
        v0 = fminf(fmaxf(v0, st->minv), st->maxv); v1 = fminf(fmaxf(v1, st->minv), st->maxv);
    }
    x0 = (int)floorf(u0) - 1; y0 = (int)floorf(v0) - 1;
    x1 = (int)ceilf(u1) + 2; y1 = (int)ceilf(v1) + 2;
    if (whole || !(u1 >= u0) || !(v1 >= v0) || x1 - x0 > 4096 || y1 - y0 > 4096 ||
        st->wms == 0 || st->wms == 3 || st->wmt == 0 || st->wmt == 3) {
        x0 = y0 = 0;            /* wrapping, or no sense to be made: all of it */
        x1 = t->w;
        y1 = t->h;
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > t->w) x1 = t->w;
    if (y1 > t->h) y1 = t->h;
    if (x1 <= x0 || y1 <= y0)
        return 0;
    *bx0 = x0; *by0 = y0; *bx1 = x1; *by1 = y1;
    return 1;
}

/* The pixels the primitive can write (its vertices' bounds, a pixel wider). */
static void gl_rself_wbox(int i, const GsCmd *cmd, int *bx0, int *by0, int *bx1, int *by1)
{
    const GlTarget *t = &tg[i];
    int n = cmd->type == 0 ? 1 : (cmd->type == 1 || cmd->type == 6) ? 2 : 3, k;
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;

    for (k = 0; k < n; k++) {
        x0 = fminf(x0, cmd->v[k].x); x1 = fmaxf(x1, cmd->v[k].x);
        y0 = fminf(y0, cmd->v[k].y); y1 = fmaxf(y1, cmd->v[k].y);
    }
    *bx0 = !(x0 >= 0) ? 0 : (int)floorf(x0) - 1;
    *by0 = !(y0 >= 0) ? 0 : (int)floorf(y0) - 1;
    *bx1 = !(x1 < t->w) ? t->w : (int)ceilf(x1) + 2;
    *by1 = !(y1 < t->h) ? t->h : (int)ceilf(y1) + 2;
    if (*bx0 < 0) *bx0 = 0;
    if (*by0 < 0) *by0 = 0;
}

/*
 * Batching draws that sample their own target. Each one reads the frame as
 * the draws before it left it, so it used to close the batch, submit
 * everything and copy its texture box to gl_rself on its own: the bridge
 * scene of event 1008 drew ~1,000 such primitives a frame (shadow strips),
 * 1,000 submits and copies, which a GTX 1050 Ti could not keep up with.
 * A primitive may join the open batch when no primitive already in it
 * writes where it reads: its box is copied (without a submit, so before the
 * batch's draws in GL order), and it reads exactly what it would have read
 * alone. The written boxes of the batch are kept (GL_RS_MAXW); a primitive
 * whose read box meets one of them closes the batch as before.
 */
#define GL_RS_MAXW 64
#define GL_RS_MAXT 256
static int gl_rs_nw, gl_rs_nt;
static short gl_rs_w[GL_RS_MAXW][4];
static float gl_rs_t[GL_RS_MAXT][6];    /* written triangles: x0 y0 x1 y1 x2 y2 */

/* The primitive as triangles in pixel coordinates (points and lines: 0). */
static int gl_rs_tris(const GsCmd *cmd, float t[2][6])
{
    const GsVertex *v = cmd->v;

    if (cmd->type == 3) {
        t[0][0] = v[0].x; t[0][1] = v[0].y; t[0][2] = v[1].x; t[0][3] = v[1].y; t[0][4] = v[2].x; t[0][5] = v[2].y;
        return 1;
    }
    if (cmd->type == 6) {
        float x0 = v[0].x, y0 = v[0].y, x1 = v[1].x, y1 = v[1].y;

        t[0][0] = x0; t[0][1] = y0; t[0][2] = x1; t[0][3] = y0; t[0][4] = x1; t[0][5] = y1;
        t[1][0] = x0; t[1][1] = y0; t[1][2] = x1; t[1][3] = y1; t[1][4] = x0; t[1][5] = y1;
        return 2;
    }
    return 0;
}

/* Do two triangles share interior? Touching along an edge or a corner is not
 * overlap (no pixel is drawn by both: the fill rule gives it to one). */
static int gl_rs_overlap(const float *a, const float *b)
{
    const float *tri[2] = { a, b };
    int w, e, k;

    for (w = 0; w < 2; w++)
        for (e = 0; e < 3; e++) {
            const float *p = tri[w];
            float nx = p[(e * 2 + 3) % 6] - p[e * 2 + 1], ny = p[e * 2] - p[(e * 2 + 2) % 6];
            float amin = 1e30f, amax = -1e30f, bmin = 1e30f, bmax = -1e30f, len = fabsf(nx) + fabsf(ny);

            if (len == 0)
                continue;
            for (k = 0; k < 3; k++) {
                float pa = (a[k * 2] * nx + a[k * 2 + 1] * ny) / len, pb = (b[k * 2] * nx + b[k * 2 + 1] * ny) / len;

                amin = fminf(amin, pa); amax = fmaxf(amax, pa);
                bmin = fminf(bmin, pb); bmax = fmaxf(bmax, pb);
            }
            if (amax <= bmin + 1e-3f || bmax <= amin + 1e-3f)
                return 0;
        }
    return 1;
}

/* Does the primitive sample its own pixels? Unfiltered, and at every vertex
 * the texel coordinate is the pixel's plus an offset inside the pixel (the
 * GS samples pixels at whole coordinates, so u = x + 0.5 reads texel x),
 * with one Q for all of them, so the interpolated offset stays inside too.
 * The shadow meshes drawn over the frame are like that (u = x + 0.5). */
static int gl_rs_identity(const GsCmd *cmd)
{
    const DrawState *st = &cmd->st;
    int n = cmd->type == 6 ? 2 : 3, k;

    if (st->linear || (cmd->type != 3 && cmd->type != 6))
        return 0;
    for (k = 0; k < n; k++) {
        const GsVertex *v = &cmd->v[k];
        float u, w;

        if (st->fst) {
            u = v->u; w = v->v;
        } else {
            if (!(v->q > 0) || v->q != cmd->v[0].q)
                return 0;
            u = v->s / v->q * st->tw; w = v->t / v->q * st->th;
        }
        if (!(u - v->x >= 0.05f && u - v->x <= 0.95f && w - v->y >= 0.05f && w - v->y <= 0.95f))
            return 0;
    }
    return 1;
}

static int gl_rself_can_join(int i, const GsCmd *cmd)
{
    int x0, y0, x1, y1, k, j, n;
    float t[2][6];

    if (gl_rs_nw >= GL_RS_MAXW || !gl_rself_box(i, cmd, &x0, &y0, &x1, &y1))
        return 0;
    if (gl_rs_identity(cmd) && gl_rs_nt + 2 <= GL_RS_MAXT) {
        /* it reads exactly the pixels it covers: those no earlier one drew */
        n = gl_rs_tris(cmd, t);
        for (k = 0; k < gl_rs_nt; k++)
            for (j = 0; j < n; j++)
                if (gl_rs_overlap(gl_rs_t[k], t[j]))
                    return 0;
        return 1;
    }
    for (k = 0; k < gl_rs_nw; k++)
        if (x0 < gl_rs_w[k][2] && gl_rs_w[k][0] < x1 && y0 < gl_rs_w[k][3] && gl_rs_w[k][1] < y1)
            return 0;
    return 1;
}

static void gl_rself_note_write(int i, const GsCmd *cmd)
{
    int x0, y0, x1, y1, n, j;
    float t[2][6];

    gl_rself_wbox(i, cmd, &x0, &y0, &x1, &y1);
    if (gl_rs_nw < GL_RS_MAXW) {
        gl_rs_w[gl_rs_nw][0] = (short)x0; gl_rs_w[gl_rs_nw][1] = (short)y0;
        gl_rs_w[gl_rs_nw][2] = (short)x1; gl_rs_w[gl_rs_nw][3] = (short)y1;
        gl_rs_nw++;
    }
    n = gl_rs_tris(cmd, t);
    if (!n)
        gl_rs_nt = GL_RS_MAXT;      /* a point or line: no exact test for the rest of the batch */
    for (j = 0; j < n && gl_rs_nt < GL_RS_MAXT; j++)
        memcpy(gl_rs_t[gl_rs_nt++], t[j], sizeof(t[j]));
}

/* gsgl_draw, upscaled: the primitive reads its texture box of target i from
 * gl_rself (texture unit 2). first: it opens a batch, so everything recorded
 * before goes to GL first; otherwise it joins the open batch. The boxes of a
 * batch are copied once, as one rectangle, when the batch closes
 * (gl_rself_flush_copy, from gl_flush): before its draws in GL order, from
 * the frame as the batches before it left it, which is what every one of
 * them reads. */
static int gl_rs_ct = -1, gl_rs_box[4];

static void gl_rself_copy(int i, const GsCmd *cmd, int first)
{
    const GlTarget *t = &tg[i];
    int x0, y0, x1, y1, s = gl_scale;

    if (first) {
        gl_submit();
        gl_rs_nw = gl_rs_nt = 0;
        gl_rs_ct = -1;
        if (!gl_rself || gl_rself_w < t->w * s || gl_rself_h < t->h * s) {
            if (gl_rself)
                GL(glDeleteTextures)(1, &gl_rself);
            gl_rself_w = t->w * s > 1024 * s ? t->w * s : 1024 * s;
            gl_rself_h = t->h * s > 512 * s ? t->h * s : 512 * s;
            GL(glGenTextures)(1, &gl_rself);
            GL(glActiveTexture)(GL_TEXTURE2);
            GL(glBindTexture)(GL_TEXTURE_2D, gl_rself);
            GL(glTexStorage2D)(GL_TEXTURE_2D, 1, GL_RGBA8, gl_rself_w, gl_rself_h);
            GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            GL(glActiveTexture)(GL_TEXTURE0);
        }
    }
    if (gl_rself_box(i, cmd, &x0, &y0, &x1, &y1)) {
        if (gl_rs_ct < 0) {
            gl_rs_ct = i;
            gl_rs_box[0] = x0; gl_rs_box[1] = y0; gl_rs_box[2] = x1; gl_rs_box[3] = y1;
        } else {
            if (x0 < gl_rs_box[0]) gl_rs_box[0] = x0;
            if (y0 < gl_rs_box[1]) gl_rs_box[1] = y0;
            if (x1 > gl_rs_box[2]) gl_rs_box[2] = x1;
            if (y1 > gl_rs_box[3]) gl_rs_box[3] = y1;
        }
    }
    gl_rself_note_write(i, cmd);
}

static void gl_rself_flush_copy(void)
{
    const GlTarget *t;
    int s = gl_scale;

    if (gl_rs_ct < 0)
        return;
    t = &tg[gl_rs_ct];
    GL(glCopyImageSubData)(t->tex, GL_TEXTURE_2D, 0, gl_rs_box[0] * s, gl_rs_box[1] * s, 0, gl_rself, GL_TEXTURE_2D, 0,
                           gl_rs_box[0] * s, gl_rs_box[1] * s, 0, (gl_rs_box[2] - gl_rs_box[0]) * s,
                           (gl_rs_box[3] - gl_rs_box[1]) * s, 1);
    gsgl_dstat[5]++;
    gl_rs_ct = -1;
}

/* per-DrawState cache of gsgl_draw (ds_serial) */
static GlKey sc_key;
static unsigned int sc_serial, sc_ver, bk_ver, sc_unsup;
static int sc_valid, sc_fetch, sc_need_z;
static uint32_t sc_zb, sc_tp0, sc_tp1;

/* front end: one primitive (submit_draw, after scissor rejection) */
static void gsgl_draw(const GsCmd *cmd)
{
    const DrawState *st = &cmd->st;
    const GsVertex *v = cmd->v;
    int rs_join = 0;
    int type = cmd->type, n = type == 0 ? 1 : (type == 1 || type == 6) ? 2 : 3, k, need_z, h, ct, zt;
    int zmode = 0, amsb = 0, fetch, rself;

    if (!gl_ready)
        return;
    gl_watch(cmd);
    if (st->fbw == 0) {
        gsgl_unsup[U_FBW0]++;
        return;
    }
    if (st->zte && st->ztst == 0)
        return;
    /* everything that depends on the DrawState alone: once per new state */
    if (sc_serial != ds_serial || !sc_valid) {
        uint32_t m = st->fbmsk & 0x7FFFFFFFu;
        int b;

        sc_valid = 1;
        sc_serial = ds_serial;
        sc_fetch = gl_needs_fetch(st);
        sc_unsup = 0;
        if (st->date && !sc_fetch)
            sc_unsup |= 1u << U_DATE;
        if (!st->colclamp && st->abe && !sc_fetch)
            sc_unsup |= 1u << U_COLCLAMP;
        if (st->pabe && st->abe && !sc_fetch)
            sc_unsup |= 1u << U_PABE;
        if (st->fpsm == PSMCT16 || st->fpsm == PSMCT16S)
            sc_unsup |= 1u << U_CT16;
        if (st->scx1 >= (int)st->fbw * 64)
            sc_unsup |= 1u << U_WIDE;
        for (b = 0; b < 32 && !sc_fetch; b += 8)
            if (((m >> b) & 0xFF) != 0 && ((m >> b) & 0xFF) != 0xFF && !(b == 24 && ((st->fbmsk >> 24) == 0x80)))
                sc_unsup |= 1u << U_FBMSK;
        sc_need_z = st->zte && (st->ztst >= 2 || !st->zmsk);
        sc_zb = gl_zbits(st->zpsm);
        if (sc_need_z && sc_zb == 32)
            sc_unsup |= 1u << U_Z32;
        sc_tp0 = 1;
        sc_tp1 = 0;
        if (st->tme) {      /* texture pages: as submit_draw */
            uint64_t t0 = st->cx.tex0;
            uint32_t tw = 1u << BITS(t0, 26, 4), th = 1u << BITS(t0, 30, 4), tbw = BITS(t0, 14, 6) * 64;
            uint32_t bytes = (tw > tbw ? tw : tbw) * th * psm_bits(BITS(t0, 20, 6)) / 8;

            sc_tp0 = BITS(t0, 0, 14) / 32;
            sc_tp1 = (BITS(t0, 0, 14) * 256 + bytes) / 8192 + 1;
            if (sc_tp1 >= NPAGES)
                sc_tp1 = NPAGES - 1;
        }
        memset(&sc_key, 0, sizeof(sc_key));
        sc_key.st = *st;
        sc_key.st.c = NULL;
        sc_ver++;
    }
    fetch = sc_fetch;
    if (sc_unsup) {
        int u;

        for (u = 0; u < U_COUNT; u++)
            if (sc_unsup & (1u << u))
                gsgl_unsup[u]++;
    }
    if (type == 1)
        gsgl_unsup[U_LINE]++;
    if (type == 0)
        gsgl_unsup[U_POINT]++;
    need_z = sc_need_z;
    if (need_z && sc_zb != 32) {
        int hi = 0;

        for (k = 0; k < n; k++)
            hi += v[k].z >= (double)(1u << sc_zb);
        if (hi == n)
            zmode = 1;
        else if (hi)
            gsgl_unsup[U_ZMIXED]++;
    }
    /* upscaled, a draw sampling the frame it draws into (CT32/CT24, same
     * base and width: the drop shadow testing alpha the back faces wrote)
     * reads a snapshot of it at full resolution instead of a 1x resolve */
    rself = gl_scale > 1 && st->tme && st->tbp == st->fbp && st->tbw == st->fbw &&
            (st->tpsm == PSMCT32 || st->tpsm == PSMCT24) && (st->fpsm == PSMCT32 || st->fpsm == PSMCT24);
    if (sc_tp0 <= sc_tp1 && !rself)
        gl_mem_read(sc_tp0, sc_tp1);
    h = (cmd->ymax + 1 + 63) & ~63;
    if (h > 2048)
        h = 2048;
    ct = gl_target_get(st->fbp, st->fbw, st->fpsm, h, 0);
    if (rself) {
        uint32_t p;

        for (p = sc_tp0; p <= sc_tp1 && p < NPAGES; p++)
            if (pg_owner[p] >= 0 && pg_owner[p] != ct)
                gl_resolve(pg_owner[p]);
    }
    zt = need_z ? gl_target_get(st->zbp, st->fbw, st->zpsm, h, 1) : -1;
    if ((st->fbmsk & 0x80000000u) && !fetch) {
        if (tg[ct].amsb >= 0)
            amsb = 1 + tg[ct].amsb;
        else {
            amsb = 2;           /* assume set (the frame clear writes alpha 0x80) */
            gsgl_unsup[U_AMSB]++;
        }
    }
    /* the key is sc_key (the state) plus these: compare the state by its version */
    sc_key.prim = type == 0 ? GL_POINTS : type == 1 ? GL_LINES : GL_TRIANGLES;
    sc_key.ct = ct;
    sc_key.zt = zt;
    sc_key.zmode = zmode;
    sc_key.amsb = amsb;
    sc_key.clut_row = 0;
    sc_key.clut16 = 0;
    sc_key.rself = rself;
    if (st->tme && psm_is_indexed(st->tpsm)) {
        sc_key.clut_row = gl_clut_row;
        sc_key.clut16 = gl_clut16;
    }
    sc_key.hd = rself ? 0 : hdtex_key(st, sc_ver, sc_key.clut_row);
    if (gl_nv + 6 > GL_MAXV || gl_nb >= GL_MAXB - 1)
        gl_submit();
    rs_join = 0;
    if (gl_open && rself) {
        if (bk.rself && bk.ct == ct && gl_rself_can_join(ct, cmd))
            rs_join = 1;        /* reads nothing the open batch writes */
        else
            gl_flush();         /* reads the frame as the ones before left it */
    }
    if (gl_open) {
        /* same state version: only the small fields can differ; a new version
         * (any register written) may still decode to the same state */
        int same = bk_ver == sc_ver ? !memcmp(&sc_key.prim, &bk.prim, sizeof(GlKey) - offsetof(GlKey, prim))
                                    : !memcmp(&sc_key, &bk, sizeof(GlKey));

        if (same)
            bk_ver = sc_ver;
        else {
            gl_flush();
        }
    }
    if (!gl_open) {
        /* claims may reload or resolve, which submits: open the batch after */
        gl_target_claim(ct);
        if (zt >= 0) {
            if (st->zmsk)
                gl_target_sync(zt);
            else
                gl_target_claim(zt);
        }
        if (rself)
            gl_rself_copy(ct, cmd, 1);
        gl_open = 1;
        bk = sc_key;
        bk_ver = sc_ver;
        gl_bstart = gl_nv;
    }
    else if (rs_join)
        gl_rself_copy(ct, cmd, 0);  /* joins: its box, before the batch draws */
    switch (type) {
    case 0:
        gl_vert(&v[0], &v[0], v[0].u, v[0].v, v[0].s, v[0].t);
        break;
    case 1:
        gl_vert(&v[0], &v[0], v[0].u, v[0].v, v[0].s, v[0].t);
        gl_vert(&v[1], st->iip ? &v[1] : &v[1], v[1].u, v[1].v, v[1].s, v[1].t);
        break;
    case 3:
        for (k = 0; k < 3; k++)
            gl_vert(&v[k], &v[k], v[k].u, v[k].v, v[k].s, v[k].t);
        break;
    case 6: {           /* two triangles; colour, Z, fog and Q of the second vertex */
        const GsVertex *a = &v[0], *b = &v[1];
        GsVertex c0 = *a, c1 = *a, c2 = *a, c3 = *a, sa, sb;

        if (gl_scale > 1) {
            /* upscaled: the edges on the GS pixels the sprite covers at 1x
             * (x0 <= x < x1 at the pixels' sample points), so a sliver
             * between two sample points stays invisible (hairlines along the
             * battle BG/AP bars) and neighbouring sprites meet without gaps;
             * the texture coordinates follow the moved edges */
            float x0 = fminf(a->x, b->x), x1 = fmaxf(a->x, b->x), y0 = fminf(a->y, b->y), y1 = fmaxf(a->y, b->y);
            float nx0 = ceilf(x0) - 0.5f, nx1 = ceilf(x1) - 0.5f, ny0 = ceilf(y0) - 0.5f, ny1 = ceilf(y1) - 0.5f;

            if (nx1 <= nx0 || ny1 <= ny0)
                break;          /* covers no pixel at 1x */
            sa = *a;
            sb = *b;
#define SNAPAX(P, Q, A, LO, HI, NLO, NHI) do { \
                float d = (Q)->A - (P)->A; \
                if (d != 0) { \
                    float ka = ((P)->A <= (Q)->A ? (NLO) : (NHI)), kb = ((P)->A <= (Q)->A ? (NHI) : (NLO)); \
                    float fa = (ka - (P)->A) / d, fb = (kb - (P)->A) / d; \
                    float ua = (P)->u + ((Q)->u - (P)->u) * fa, ub = (P)->u + ((Q)->u - (P)->u) * fb; \
                    float sa_ = (P)->s + ((Q)->s - (P)->s) * fa, sb_ = (P)->s + ((Q)->s - (P)->s) * fb; \
                    float va = (P)->v + ((Q)->v - (P)->v) * fa, vb = (P)->v + ((Q)->v - (P)->v) * fb; \
                    float ta = (P)->t + ((Q)->t - (P)->t) * fa, tb = (P)->t + ((Q)->t - (P)->t) * fb; \
                    if (#A[0] == 'x') { sa.u = ua; sb.u = ub; sa.s = sa_; sb.s = sb_; } \
                    else { sa.v = va; sb.v = vb; sa.t = ta; sb.t = tb; } \
                    sa.A = ka; sb.A = kb; \
                } } while (0)
            SNAPAX(a, b, x, x0, x1, nx0, nx1);
            SNAPAX(a, b, y, y0, y1, ny0, ny1);
#undef SNAPAX
            a = &sa;
            b = &sb;
            c0 = c1 = c2 = c3 = *a;
        }

        c1.x = b->x;
        c2.y = b->y;
        c3.x = b->x; c3.y = b->y;
        gl_vert(&c0, b, a->u, a->v, a->s, a->t);
        gl_vert(&c1, b, b->u, a->v, b->s, a->t);
        gl_vert(&c2, b, a->u, b->v, a->s, b->t);
        gl_vert(&c1, b, b->u, a->v, b->s, a->t);
        gl_vert(&c3, b, b->u, b->v, b->s, b->t);
        gl_vert(&c2, b, a->u, b->v, a->s, b->t);
        break;
    }
    }
    tg[ct].drawn = 1;
    if (zt >= 0 && !st->zmsk)
        tg[zt].drawn = 1;
    /* alpha bit 7 of the buffer: known after a full-size clear, unknown after other alpha writes */
    if (!(st->fbmsk & 0x80000000u) && (st->fbmsk >> 24) != 0xFF) {
        /* every pixel's colour written: no alpha test, ALWAYS, or AFAIL FB_ONLY
         * (the frame clear is ATST NEVER + FB_ONLY) */
        int all = !st->ate || st->atst == 1 || st->afail == 1;
        /* (the written alpha is the source alpha, blended or not; pixels as draw_sprite covers them) */
        int full = type == 6 && !st->tme && all &&
                   iceil(fminf(v[0].x, v[1].x)) <= 0 && iceil(fmaxf(v[0].x, v[1].x)) >= tg[ct].w &&
                   iceil(fminf(v[0].y, v[1].y)) <= 0 && iceil(fmaxf(v[0].y, v[1].y)) >= tg[ct].h &&
                   st->scx0 == 0 && st->scy0 == 0 && st->scx1 >= tg[ct].w - 1 && st->scy1 >= tg[ct].h - 1;

        tg[ct].amsb = full ? ((((int)v[1].a | (int)(BITS(st->cx.fba, 0, 1) << 7)) >> 7) & 1) : -1;
    }
}

static void gl_draw_init(void)
{
    char defs[4096];
    const char *vsrc[3], *fsrc[7];
    int k;
#define SDEF(n) o += snprintf(defs + o, sizeof(defs) - o, "#define " #n " %d\n", n);
    int o = 0;
    SLIST(SDEF)
    o += snprintf(defs + o, sizeof(defs) - o, "#define S_COUNT %d\n#define GSCALE %d\n", S_COUNT, gl_scale);
#undef SDEF
    o += snprintf(defs + o, sizeof(defs) - o, "%s", hdtex_init());
    p_glClipControl = (PFNGLCLIPCONTROLPROC)SDL_GL_GetProcAddress("glClipControl");
    gl_clipctl = p_glClipControl != NULL;
    p_glTextureBarrier = (PFNGLTEXTUREBARRIERPROC)SDL_GL_GetProcAddress("glTextureBarrier");
    if (!p_glTextureBarrier && SDL_GL_ExtensionSupported("GL_NV_texture_barrier"))
        p_glTextureBarrier = (PFNGLTEXTUREBARRIERPROC)SDL_GL_GetProcAddress("glTextureBarrierNV");
    if (getenv("XENO_PC_GL_NOFETCH"))
        p_glTextureBarrier = NULL;
    if (!p_glTextureBarrier)
        pc_log("gsgl: no glTextureBarrier: blending by destination alpha, FBMSK bits and DATE are approximated");
    if (gl_clipctl) {
        /* window y = GS y (row 0 at the top, D3D-style fill rule) and depth 0..1 */
        p_glClipControl(GL_UPPER_LEFT, GL_ZERO_TO_ONE);
        o += snprintf(defs + o, sizeof(defs) - o, "#define YSIGN -1.0\n#define ZMAP(d) (d)\n");
    } else {
        pc_log("gsgl: no glClipControl: edge pixels and depth precision will differ");
        o += snprintf(defs + o, sizeof(defs) - o, "#define YSIGN 1.0\n#define ZMAP(d) ((d) * 2.0 - 1.0)\n");
    }
    for (k = 0; k < 2; k++) {
        vsrc[0] = "#version 430\n"; vsrc[1] = defs; vsrc[2] = glsl_vs;
        fsrc[0] = "#version 430\n"; fsrc[1] = defs; fsrc[2] = k ? "#define FRAGDEPTH 1\n" : "";
        fsrc[3] = glsl_tab; fsrc[4] = glsl_frag_mem; fsrc[5] = glsl_addr; fsrc[6] = glsl_fs;
        gl_pdraw[k] = gl_link(gl_shader(GL_VERTEX_SHADER, vsrc, 3, "draw vs"), gl_shader(GL_FRAGMENT_SHADER, fsrc, 7, "draw fs"), "draw");
        gl_sloc[k] = GL(glGetUniformLocation)(gl_pdraw[k], "u_apass");
        vsrc[2] = glsl_vs_full;
        fsrc[2] = k ? "#define DEPTH 1\n" : "";
        fsrc[6] = glsl_fs_reload;
        gl_preload[k] = gl_link(gl_shader(GL_VERTEX_SHADER, vsrc, 3, "reload vs"), gl_shader(GL_FRAGMENT_SHADER, fsrc, 7, "reload fs"), "reload");
        gl_rloc[k] = GL(glGetUniformLocation)(gl_preload[k], "r");
    }
    vsrc[2] = glsl_vs_full;
    fsrc[2] = glsl_fs_fbimg;
    gl_pfbimg = gl_link(gl_shader(GL_VERTEX_SHADER, vsrc, 3, "fbimg vs"), gl_shader(GL_FRAGMENT_SHADER, fsrc, 3, "fbimg fs"), "fbimg");
    gl_fbimg_lrc = GL(glGetUniformLocation)(gl_pfbimg, "rc");
    gl_fbimg_lra = GL(glGetUniformLocation)(gl_pfbimg, "ra");
    GL(glGenVertexArrays)(1, &gl_vao);
    GL(glBindVertexArray)(gl_vao);
    GL(glGenBuffers)(1, &gl_vbo);
    GL(glBindBuffer)(GL_ARRAY_BUFFER, gl_vbo);
    GL(glBufferData)(GL_ARRAY_BUFFER, sizeof(gl_v), NULL, GL_STREAM_DRAW);
#define OFF(f) ((const void *)offsetof(GlVert, f))
    GL(glVertexAttribPointer)(0, 2, GL_FLOAT, GL_FALSE, sizeof(GlVert), OFF(x));
    GL(glVertexAttribIPointer)(1, 1, GL_UNSIGNED_INT, sizeof(GlVert), OFF(z));
    GL(glVertexAttribPointer)(2, 4, GL_FLOAT, GL_FALSE, sizeof(GlVert), OFF(r));
    GL(glVertexAttribPointer)(3, 1, GL_FLOAT, GL_FALSE, sizeof(GlVert), OFF(fog));
    GL(glVertexAttribPointer)(4, 3, GL_FLOAT, GL_FALSE, sizeof(GlVert), OFF(s));
    GL(glVertexAttribPointer)(5, 2, GL_FLOAT, GL_FALSE, sizeof(GlVert), OFF(u));
    GL(glVertexAttribIPointer)(6, 1, GL_UNSIGNED_INT, sizeof(GlVert), OFF(sid));
#undef OFF
    for (k = 0; k < 7; k++)
        GL(glEnableVertexAttribArray)(k);
    GL(glGenFramebuffers)(1, &gl_fbo);
    GL(glGenFramebuffers)(1, &gl_fbo_reload);
    GL(glPointSize)((float)gl_scale);  /* a GS point or line is one pixel wide */
    GL(glLineWidth)((float)gl_scale);
    while (GL(glGetError)() != GL_NO_ERROR)
        ;                       /* wide lines unsupported: they stay thin */
    memset(pg_owner, 0xFF, sizeof(pg_owner));
    gl_b = malloc(sizeof(GlBatch) * GL_MAXB);
    gl_fix = malloc(sizeof(GlFix) * GL_MAXB);
    gl_sv = malloc(sizeof(gl_sv[0]) * GL_MAXB);
    gl_bsid = malloc(sizeof(int) * GL_MAXB);
    GL(glGenBuffers)(1, &gl_sbuf);
}

/* ---- host -> local ---- */

/* A full-frame picture just uploaded (gl_trx_buf): if pc_fbimg has a
 * replacement, GS memory gets it at 1x (in place of the upload) and the next
 * reload of the frame buffer draws it at full resolution. u: P_UPLOAD's. */
static int gl_fbimg(const TrxState *t, uint32_t *u)
{
    uint32_t n = t->w * t->h, i, bytes;
    const PcFbImg *im;
    uint32_t *px;
    int ct24 = t->psm == PSMCT24;

    if (!pc_fbimg_any() && !getenv("XENO_PC_SCREEN_DUMP"))
        return 0;
    px = malloc((size_t)n * 4);

    for (i = 0; i < n; i++)
        px[i] = ct24 ? (uint32_t)gl_trx_buf[i * 3] | (uint32_t)gl_trx_buf[i * 3 + 1] << 8 |
                       (uint32_t)gl_trx_buf[i * 3 + 2] << 16
                     : (uint32_t)gl_trx_buf[i * 4] | (uint32_t)gl_trx_buf[i * 4 + 1] << 8 |
                       (uint32_t)gl_trx_buf[i * 4 + 2] << 16 | (uint32_t)gl_trx_buf[i * 4 + 3] << 24;
    im = pc_fbimg_lookup(px, (int)t->w, (int)t->h, pc_widescreen);
    free(px);
    if (!im)
        return 0;
    for (i = 0; i < n; i++) {
        uint32_t v = im->lo[i];

        if (ct24) {
            gl_trx_buf[i * 3] = (uint8_t)v;
            gl_trx_buf[i * 3 + 1] = (uint8_t)(v >> 8);
            gl_trx_buf[i * 3 + 2] = (uint8_t)(v >> 16);
        } else {
            memcpy(gl_trx_buf + i * 4, &v, 4);
        }
    }
    bytes = n * (ct24 ? 3 : 4);
    memset(gl_trx_buf + bytes, 0, 4);
    GL(glBindBuffer)(GL_SHADER_STORAGE_BUFFER, gl_src);
    GL(glBufferSubData)(GL_SHADER_STORAGE_BUFFER, 0, (bytes + 3) & ~3u, gl_trx_buf);
    u[7] = bytes;
    u[8] = n;
    gl_run(P_UPLOAD, u, 9, n);
    if (im->serial != gl_fbimg_serial) {
        int levels = 1, m = im->hw > im->hh ? im->hw : im->hh;

        while (m >>= 1)
            levels++;
        if (gl_fbimg_tex)
            GL(glDeleteTextures)(1, &gl_fbimg_tex);
        GL(glGenTextures)(1, &gl_fbimg_tex);
        GL(glBindTexture)(GL_TEXTURE_2D, gl_fbimg_tex);
        GL(glTexStorage2D)(GL_TEXTURE_2D, levels, GL_RGBA8, im->hw, im->hh);
        GL(glTexSubImage2D)(GL_TEXTURE_2D, 0, 0, 0, im->hw, im->hh, GL_RGBA, GL_UNSIGNED_BYTE, im->hd);
        GL(glGenerateMipmap)(GL_TEXTURE_2D);
        GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        GL(glBindTexture)(GL_TEXTURE_2D, 0);
        gl_fbimg_serial = im->serial;
    }
    gl_fbo_img.active = 1;
    gl_fbo_img.bp = t->bp;
    gl_fbo_img.bw = t->bw;
    page_rows(t->bp, t->bw, t->psm, (int)t->sy, (int)(t->sy + t->h - 1), &gl_fbo_img.p0, &gl_fbo_img.p1);
    gl_fbo_img.rc[0] = (float)(t->sx + (uint32_t)im->x0);
    gl_fbo_img.rc[1] = (float)t->sy;
    gl_fbo_img.rc[2] = (float)(im->x1 - im->x0);
    gl_fbo_img.rc[3] = (float)t->h;
    gl_fbo_img.alpha = (float)im->alpha / 255.0f;
    return 1;
}

static void gl_trx_dispatch(void)
{
    const TrxState *t = &gtrx.st;
    uint32_t bits = psm_bits_trx(t->psm), npix, u[9];

    if (!gtrx.active)
        return;
    gtrx.active = 0;
    if (!gtrx.got)
        return;
    npix = (uint32_t)((uint64_t)gtrx.got * 8 / bits);
    if (t->w && npix > t->w * t->h)
        npix = t->w * t->h;
    if (!t->w && npix > t->h)
        npix = t->h;
    {
        uint32_t p0, p1;

        if (t->w)
            page_rect(t->bp, t->bw, t->psm, (int)t->sx, (int)t->sy, (int)(t->sx + t->w - 1), (int)(t->sy + (t->h ? t->h : 1) - 1), &p0, &p1);
        else
            page_rows(t->bp, t->bw, t->psm, (int)t->sy, (int)(t->sy + (t->h ? t->h : 1) - 1), &p0, &p1);
        gl_mem_write(p0, p1);
    }
    memset(gl_trx_buf + gtrx.got, 0, 4);
    GL(glBindBuffer)(GL_SHADER_STORAGE_BUFFER, gl_src);
    GL(glBufferSubData)(GL_SHADER_STORAGE_BUFFER, 0, (gtrx.got + 3) & ~3u, gl_trx_buf);
    u[0] = t->bp; u[1] = t->bw; u[2] = t->psm; u[3] = t->sx; u[4] = t->sy;
    u[5] = t->w; u[6] = t->h; u[7] = gtrx.got; u[8] = npix;
    gl_run(P_UPLOAD, u, 9, npix);
    gsgl_stat[0]++;
    if (gtrx.ws && gtrx.got >= gtrx.expected && t->w * t->h <= GL_TMP_WORDS && gl_fbimg(t, u)) {
        /* replaced (pc_fbimg.c) */
    } else if (gtrx.ws && pc_widescreen && gtrx.got >= gtrx.expected && t->w * t->h <= GL_TMP_WORDS) {
        /* widescreen: ws_squeeze_rect */
        static float sx[4096];
        float cx = (int)t->w * 0.5f;
        uint32_t x;

        for (x = 0; x < t->w && x < 4096; x++)
            sx[x] = cx + ((float)x + 0.5f - cx) / WS_SQUEEZE - 0.5f;
        GL(glBufferSubData)(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)x * 4, sx);
        gl_run(P_GATHER, u, 7, t->w * t->h);
        gl_run(P_SQUEEZE, u, 7, t->w * t->h);
        gsgl_stat[3]++;
    }
}

static void gsgl_trx_begin(const TrxState *st, int ws)
{
    gl_trx_dispatch();      /* an unfinished transfer before it: what arrived */
    hdtex_trx_begin(st);
    gtrx.st = *st;
    gtrx.ws = ws;
    gtrx.got = 0;
    gtrx.expected = (uint32_t)(((uint64_t)st->w * st->h * psm_bits_trx(st->psm) + 7) / 8);
    if (gtrx.expected > GL_SRC_BYTES)
        gtrx.expected = GL_SRC_BYTES;
    gtrx.active = 1;
}

static void gsgl_trx_data(const uint8_t *p, uint32_t bytes)
{
    uint32_t n;

    hdtex_trx_data(p, bytes);
    if (!gtrx.active)
        return;
    n = gtrx.expected - gtrx.got;
    if (n > bytes)
        n = bytes;
    memcpy(gl_trx_buf + gtrx.got, p, n);
    gtrx.got += n;
    if (gtrx.got >= gtrx.expected)
        gl_trx_dispatch();
}

/* ---- local -> local (local_copy) ---- */

static void gsgl_copy(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg)
{
    uint32_t w = BITS(trxreg, 0, 12), h = BITS(trxreg, 32, 12), u[7];

    gl_trx_dispatch();
    hdtex_copy(bitbltbuf, trxpos, trxreg);
    if ((uint64_t)w * h > GL_TMP_WORDS || !w || !h)
        return;
    {
        uint32_t p0, p1;

        page_rect(BITS(bitbltbuf, 0, 14), BITS(bitbltbuf, 16, 6), BITS(bitbltbuf, 24, 6),
                  (int)BITS(trxpos, 0, 11), (int)BITS(trxpos, 16, 11),
                  (int)(BITS(trxpos, 0, 11) + w - 1), (int)(BITS(trxpos, 16, 11) + h - 1), &p0, &p1);
        gl_submit();
        gl_mem_read(p0, p1);
        page_rect(BITS(bitbltbuf, 32, 14), BITS(bitbltbuf, 48, 6), BITS(bitbltbuf, 56, 6),
                  (int)BITS(trxpos, 32, 11), (int)BITS(trxpos, 48, 11),
                  (int)(BITS(trxpos, 32, 11) + w - 1), (int)(BITS(trxpos, 48, 11) + h - 1), &p0, &p1);
        gl_mem_write(p0, p1);
    }
    u[0] = BITS(bitbltbuf, 0, 14); u[1] = BITS(bitbltbuf, 16, 6); u[2] = BITS(bitbltbuf, 24, 6);
    u[3] = BITS(trxpos, 0, 11); u[4] = BITS(trxpos, 16, 11); u[5] = w; u[6] = h;
    gl_run(P_GATHER, u, 7, w * h);
    u[0] = BITS(bitbltbuf, 32, 14); u[1] = BITS(bitbltbuf, 48, 6); u[2] = BITS(bitbltbuf, 56, 6);
    u[3] = BITS(trxpos, 32, 11); u[4] = BITS(trxpos, 48, 11);
    gl_run(P_SCATTER, u, 7, w * h);
    gsgl_stat[1]++;
    if (gs_gl == 2) {       /* comparison: a copy out of drawn pages lands drawn */
        uint32_t s0, s1, d0, d1, p;
        int drawn = 0;

        page_rows(BITS(bitbltbuf, 0, 14), BITS(bitbltbuf, 16, 6), BITS(bitbltbuf, 24, 6),
                  (int)BITS(trxpos, 16, 11), (int)(BITS(trxpos, 16, 11) + h - 1), &s0, &s1);
        for (p = s0; p <= s1; p++)
            drawn |= gl_drawn[p];
        if (drawn) {
            page_rows(u[0], u[1], u[2], (int)u[4], (int)(u[4] + h - 1), &d0, &d1);
            for (p = d0; p <= d1; p++)
                gl_drawn[p] = 1;
        }
    }
}

static void gl_clut_dispatch(void)
{
    uint32_t u[2] = { gl_cq_base, gl_cq_n };

    if (!gl_cq_n)
        return;
    GL(glBindBuffer)(GL_SHADER_STORAGE_BUFFER, gl_cqbuf);
    GL(glBufferSubData)(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)gl_cq_n * 44 * 4, gl_cq);
    gl_run(P_CLUT, u, 2, gl_cq_n * 512);
    gl_cq_n = 0;
}

/* ---- CLUT (clut_load, with its own CBP0/CBP1 cache) ----
 * Returns 1 when a new row was made (the GS reloaded its CLUT buffer). */
static int gsgl_clut(uint64_t tex0, uint64_t texclut)
{
    uint32_t psm = BITS(tex0, 20, 6), cbp = BITS(tex0, 37, 14), cld = BITS(tex0, 61, 3);
    uint32_t u[10], prev = gl_clut_row;

    switch (cld) {
    case 0: return 0;
    case 1: break;
    case 2: gl_cbp0 = cbp; break;
    case 3: gl_cbp1 = cbp; break;
    case 4: if (cbp == gl_cbp0) return 0; gl_cbp0 = cbp; break;
    case 5: if (cbp == gl_cbp1) return 0; gl_cbp1 = cbp; break;
    default: return 0;
    }
    if (!psm_is_indexed(psm))
        return 0;
    gl_trx_dispatch();
    hdtex_clut(tex0, texclut);
    {   /* the CLUT's pages, read from memory */
        uint32_t p0 = cbp / 32, p1 = (cbp * 256 + 1024) / 8192 + 1;

        if (BITS(tex0, 55, 1))
            page_rows(cbp, BITS(texclut, 0, 6), BITS(tex0, 51, 4), (int)BITS(texclut, 12, 10), (int)BITS(texclut, 12, 10), &p0, &p1);
        gl_mem_read(p0, p1 < NPAGES ? p1 : NPAGES - 1);
    }
    gl_clut16 = BITS(tex0, 51, 4) != PSMCT32 && BITS(tex0, 51, 4) != PSMCT24;
    gl_clut_row = (gl_clut_row + 1) % GL_CLUT_ROWS;
    if (!gl_clut_row)
        gl_clut_row = 1;    /* row 0 stays all zero */
    u[0] = prev; u[1] = gl_clut_row; u[2] = psm == PSMT8 || psm == PSMT8H; u[3] = cbp;
    u[4] = BITS(tex0, 51, 4); u[5] = BITS(tex0, 55, 1); u[6] = BITS(tex0, 56, 5);
    u[7] = BITS(texclut, 0, 6); u[8] = BITS(texclut, 6, 6) * 16; u[9] = BITS(texclut, 12, 10);
    {   /* queue it (gl_clut_dispatch builds every queued row at once) */
        uint32_t *q, k;

        if (gl_cq_n == GL_CQ_MAX)
            gl_clut_dispatch();
        if (!gl_cq_n) {
            gl_cq_base = prev;
            memset(gl_cq_bs, 0xFF, sizeof(gl_cq_bs));
        }
        q = &gl_cq[gl_cq_n * 44];
        q[0] = u[2]; q[1] = cbp; q[2] = u[4]; q[3] = u[5]; q[4] = u[6]; q[5] = u[7]; q[6] = u[8]; q[7] = u[9];
        q[8] = gl_clut_row; q[9] = q[10] = q[11] = 0;
        if (u[2])
            for (k = 0; k < 16; k++)
                gl_cq_bs[k] = gl_cq_n;
        else
            gl_cq_bs[u[6] & 31] = gl_cq_n;
        memcpy(&q[12], gl_cq_bs, sizeof(gl_cq_bs));
        gl_cq_n++;
    }
    gsgl_stat[2]++;
    if (gs_gl == 2 && gl_clut_ok) {
        uint32_t p0 = cbp / 32, p1 = (cbp * 256 + 1024) / 8192 + 1, p;
        int drawn = !gl_clut_ok[prev] && prev;      /* built on a row that differs */

        if (u[5])           /* CSM2: the row of the CLUT image it reads */
            page_rows(cbp, u[7], u[4], (int)u[9], (int)u[9], &p0, &p1);
        for (p = p0; p <= p1 && p < NPAGES; p++)
            drawn |= gl_drawn[p];
        gl_clut_ok[gl_clut_row] = !drawn;
    }
    return 1;
}

/* comparison: the software GS's CLUT buffer after the same load */
static void gsgl_clut_expect(const uint32_t *clut512)
{
    if (gl_clut_ref)
        memcpy(&gl_clut_ref[(size_t)gl_clut_row * 512], clut512, 2048);
}

/* comparison: the software GS drew into pages p0..p1 */
static void gsgl_note_draw(uint32_t p0, uint32_t p1)
{
    uint32_t p;

    for (p = p0; p <= p1 && p < NPAGES; p++)
        gl_drawn[p] = 1;
}

/* Reads w x h pixels of a buffer out of GL memory as RGBA (gs_read_rect32). */
void gsgl_read_rect32(uint32_t bp, uint32_t bw, uint32_t psm, int x0, int y0, int w, int h, uint32_t *out)
{
    uint32_t u[7] = { bp, bw, psm, (uint32_t)x0, (uint32_t)y0, (uint32_t)w, (uint32_t)h };

    uint32_t p0, p1;

    gl_trx_dispatch();
    gl_submit();
    page_rows(bp, bw, psm, y0, y0 + h - 1, &p0, &p1);
    gl_mem_read(p0, p1);
    gl_run(P_DECODE, u, 7, (uint32_t)(w * h));
    GL(glBindBuffer)(GL_SHADER_STORAGE_BUFFER, gl_out);
    GL(glGetBufferSubData)(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)w * h * 4, out);
}

/* GPU presenting (see "Presenting from the GPU" below) */
#define GP_N 3
static struct {
    GLuint tex;
    int tw, th;                 /* allocated */
    int w, h;                   /* in use (scaled) */
    GLsync made;                /* GIF thread: copy done */
    GLsync used;                /* window thread: last draw from it done */
} gp[GP_N];
static pthread_mutex_t gp_lock = PTHREAD_MUTEX_INITIALIZER;
static int gp_ready = -1, gp_inuse = -1;    /* gp_ready -1: show the snapshot */
static volatile int gp_on;                  /* the window presents from the GPU */
static int gp_snap_wanted;                  /* frame dumps / control-file shots need the 1x readback */
static SDL_Window *gp_win;
static SDL_GLContext gp_ctx;
static GLuint gp_prog, gp_vao, gp_stex, gp_mtex;
static GLint gp_uloc;
static int gp_sw, gp_sh, gp_mw, gp_mh;      /* snapshot / movie texture sizes */
static int gp_publish(uint32_t bp, uint32_t bw, uint32_t psm, int x0, int y0, int w, int h);

/* Display readout without waiting for the GPU (gs_capture_now, GIF thread):
 * the shown rectangle is decoded and copied to a staging buffer behind a
 * fence; gsgl_poll_readback hands it to the readout pool once the GPU is
 * done (the GIF thread polls while idle and waits before it sleeps). */
#define GL_RB_N 3
static struct {
    GLuint buf;
    GLsync fence;
    int k, bytes, busy;
    unsigned int seq;
    GLsizeiptr size;
} gl_rb[GL_RB_N];
static int gl_rb_pending;

/* Finishes readbacks whose fence has signalled (all of them when wait). */
int gsgl_poll_readback(int wait)
{
    for (;;) {
        int i, o = -1;
        GLenum r;

        for (i = 0; i < GL_RB_N; i++)       /* the oldest first */
            if (gl_rb[i].busy && (o < 0 || (int)(gl_rb[i].seq - gl_rb[o].seq) < 0))
                o = i;
        if (o < 0)
            return 0;
        r = GL(glClientWaitSync)(gl_rb[o].fence, wait ? GL_SYNC_FLUSH_COMMANDS_BIT : 0, wait ? 1000000000ull : 0);
        if (r != GL_ALREADY_SIGNALED && r != GL_CONDITION_SATISFIED)
            return gl_rb_pending;
        GL(glDeleteSync)(gl_rb[o].fence);
        GL(glBindBuffer)(GL_COPY_READ_BUFFER, gl_rb[o].buf);
        GL(glGetBufferSubData)(GL_COPY_READ_BUFFER, 0, gl_rb[o].bytes, ro_buf[gl_rb[o].k]);
        gl_rb[o].busy = 0;
        gl_rb_pending--;
        ro_publish(gl_rb[o].k, gl_rb[o].seq);
    }
}

/* XENO_PC_GL_SHOT_DIR=<dir>: every XENO_PC_GL_SHOT_EVERY-th (300) frame, the
 * displayed buffer at the drawing resolution as stored (16:9 squeezed into
 * 512 columns in widescreen), from its target: works headless (where the
 * XENO_PC_SHOT_DIR dumps are 1x). */
static void gl_debug_shot(uint32_t bp, uint32_t bw, uint32_t psm, int x0, int y0, int w, int h)
{
    static unsigned int nshot;
    const char *dir = getenv("XENO_PC_GL_SHOT_DIR");
    int every = getenv("XENO_PC_GL_SHOT_EVERY") ? atoi(getenv("XENO_PC_GL_SHOT_EVERY")) : 300;
    int i, s = gl_scale, x, y;
    uint8_t *px;
    char path[512];
    FILE *f;
    GlTarget *t;

    if (!dir || !*dir || every <= 0 || ++nshot % (unsigned)every)
        return;
    for (i = 0; i < GL_MAXT; i++)
        if (tg[i].used && !tg[i].depth && tg[i].bp == bp && tg[i].bw == bw && !tg[i].stale &&
            (tg[i].psm == PSMCT32 || tg[i].psm == PSMCT24) && (psm == PSMCT32 || psm == PSMCT24))
            break;
    if (i == GL_MAXT)
        return;
    t = &tg[i];
    if (x0 + w > t->w || y0 + h > t->h)
        return;
    px = malloc((size_t)t->w * s * t->h * s * 4);
    GL(glBindTexture)(GL_TEXTURE_2D, t->tex);
    GL(glGetTexImage)(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    GL(glBindTexture)(GL_TEXTURE_2D, 0);
    snprintf(path, sizeof(path), "%s/gl_%05u.ppm", dir, nshot);
    if ((f = fopen(path, "wb")) != NULL) {
        fprintf(f, "P6\n%d %d\n255\n", w * s, h * s);
        for (y = y0 * s; y < (y0 + h) * s; y++)
            for (x = x0 * s; x < (x0 + w) * s; x++)
                fwrite(px + ((size_t)y * t->w * s + x) * 4, 1, 3, f);
        fclose(f);
    }
    free(px);
}

void gsgl_read_async(uint32_t bp, uint32_t bw, uint32_t psm, int x0, int y0, int w, int h, int k, unsigned int seq)
{
    uint32_t u[7] = { bp, bw, psm, (uint32_t)x0, (uint32_t)y0, (uint32_t)w, (uint32_t)h };
    uint32_t p0, p1;
    int i, bytes = w * h * 4;

    hdtex_frame(bp, bw, psm, x0, y0, w, h);    /* HD replacements: uploads, evictions (once per frame) */
    if (getenv("XENO_PC_GL_SHOT_DIR")) {
        gl_trx_dispatch();
        gl_submit();
        gl_debug_shot(bp, bw, psm, x0, y0, w, h);
    }
    if (__atomic_load_n(&gp_on, __ATOMIC_ACQUIRE)) {   /* the window draws from the GPU */
        int shown;

        gl_trx_dispatch();
        gl_submit();
        shown = gp_publish(bp, bw, psm, x0, y0, w, h);
        if (!shown) {
            pthread_mutex_lock(&gp_lock);
            gp_ready = -1;      /* not in a target: the window shows this readback */
            pthread_mutex_unlock(&gp_lock);
        } else if (!gp_snap_wanted) {
            pthread_mutex_lock(&cap_lock);
            ro_busy[k] = 0;     /* nobody reads the 1x copy */
            pthread_mutex_unlock(&cap_lock);
            return;
        }
    }
    gsgl_poll_readback(0);
    for (i = 0; i < GL_RB_N && gl_rb[i].busy; i++)
        ;
    if (i == GL_RB_N) {
        gsgl_poll_readback(1);
        i = 0;
    }
    gl_trx_dispatch();
    gl_submit();
    page_rows(bp, bw, psm, y0, y0 + h - 1, &p0, &p1);
    gl_mem_read(p0, p1);
    gl_run(P_DECODE, u, 7, (uint32_t)(w * h));
    if (!gl_rb[i].buf)
        GL(glGenBuffers)(1, &gl_rb[i].buf);
    GL(glBindBuffer)(GL_COPY_WRITE_BUFFER, gl_rb[i].buf);
    if (gl_rb[i].size < bytes) {
        GL(glBufferData)(GL_COPY_WRITE_BUFFER, bytes, NULL, GL_STREAM_READ);
        gl_rb[i].size = bytes;
    }
    GL(glBindBuffer)(GL_COPY_READ_BUFFER, gl_out);
    GL(glMemoryBarrier)(GL_BUFFER_UPDATE_BARRIER_BIT);
    GL(glCopyBufferSubData)(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bytes);
    gl_rb[i].fence = GL(glFenceSync)(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    GL(glFlush)();
    gl_rb[i].k = k;
    gl_rb[i].seq = seq;
    gl_rb[i].bytes = bytes;
    gl_rb[i].busy = 1;
    gl_rb_pending++;
}

/* All of GL local memory (after everything submitted). */
void gsgl_read_mem(uint32_t *out)
{
    gl_trx_dispatch();
    gl_submit();
    gl_mem_read(0, NPAGES - 1);
    GL(glBindBuffer)(GL_SHADER_STORAGE_BUFFER, gl_mem);
    GL(glGetBufferSubData)(GL_SHADER_STORAGE_BUFFER, 0, sizeof(gs_mem), out);
}

/* gs_gl == 2: starts recording what the comparison has to skip. */
void gsgl_compare_begin(void)
{
    gl_clut_ref = calloc(GL_CLUT_ROWS, 2048);
    gl_clut_ok = calloc(GL_CLUT_ROWS, 1);
}

/* gs_gl == 2 (and no raster workers, so gs_mem is current): compares GL memory
 * with gs_mem on the pages no draw touched, the CLUT rows made since the
 * last call and a display decode of an untouched region. Returns the number
 * of mismatching words; *pages = pages compared. */
unsigned int gsgl_compare(unsigned int *pages, unsigned int *clut_rows, unsigned int *clut_bad)
{
    static uint32_t *m, *rows;
    static unsigned int last_row;
    unsigned int bad = 0, np = 0, r, nr = 0, nb = 0;
    uint32_t p, i;

    if (!m) {
        m = malloc(sizeof(gs_mem));
        rows = malloc((size_t)GL_CLUT_ROWS * 2048);
    }
    gsgl_read_mem(m);
    for (p = 0; p < NPAGES; p++) {
        if (gl_drawn[p])
            continue;
        np++;
        for (i = p * 2048; i < (p + 1) * 2048; i++)
            if (m[i] != gs_mem[i]) {
                if (bad < 8)
                    pc_log("gsgl: mismatch at word %u (page %u): gl %08x sw %08x", i, p, m[i], gs_mem[i]);
                bad++;
            }
    }
    GL(glBindBuffer)(GL_SHADER_STORAGE_BUFFER, gl_clut);
    GL(glGetBufferSubData)(GL_SHADER_STORAGE_BUFFER, 0, (GLsizeiptr)GL_CLUT_ROWS * 2048, rows);
    for (r = last_row; r != gl_clut_row;) {
        r = (r + 1) % GL_CLUT_ROWS;
        if (!r)
            r = 1;
        if (!gl_clut_ok[r])
            continue;
        nr++;
        if (memcmp(&rows[r * 512], &gl_clut_ref[r * 512], 2048)) {
            if (nb < 4)
                for (i = 0; i < 512; i++)
                    if (rows[r * 512 + i] != gl_clut_ref[r * 512 + i]) {
                        pc_log("gsgl: clut row %u entry %u: gl %08x sw %08x", r, i, rows[r * 512 + i], gl_clut_ref[r * 512 + i]);
                        break;
                    }
            nb++;
        }
    }
    last_row = gl_clut_row;
    *pages = np;
    *clut_rows = nr;
    *clut_bad = nb;
    return bad;
}

/* Display decode check: the first undrawn 64x32 page read as CT32 and CT16. */
unsigned int gsgl_check_decode(void)
{
    static uint32_t a[64 * 64], b[64 * 64];
    unsigned int bad = 0;
    uint32_t p;
    int k;

    for (p = 0; p < NPAGES - 1 && (gl_drawn[p] || gl_drawn[p + 1]); p++)
        ;
    if (p >= NPAGES - 1)
        return 0;
    for (k = 0; k < 2; k++) {
        uint32_t psm = k ? PSMCT16 : PSMCT32;
        int i, h = k ? 64 : 32;

        gsgl_read_rect32(p * 32, 1, psm, 0, 0, 64, h, a);
        gs_read_rect32(p * 32, 1, psm, 0, 0, 64, h, b);
        for (i = 0; i < 64 * h; i++)
            bad += a[i] != b[i];
    }
    return bad;
}

/* gs_gl == 2: every colour target drawn since the last call, GPU against the
 * software GS (RGB as gs_read_rect32 gives it). One line per target that
 * differs; with XENO_REPLAY_DIFF_DIR, the first 30 frames with more than
 * 0.1% of pixels off by more than 8 are written as software | GPU | 8x diff.
 * Returns the number of targets compared; *bad8 = pixels off by more than 8. */
int gsgl_compare_frames(unsigned int present, double *min_psnr, unsigned long long *px, unsigned long long *bad8)
{
    static uint32_t *a, *b;
    static int dumps;
    int i, nt = 0;

    if (!a) {
        a = malloc(2048 * 2048 * 4);
        b = malloc(2048 * 2048 * 4);
    }
    gl_submit();
    for (i = 0; i < GL_MAXT; i++) {
        GlTarget *t = &tg[i];
        int w, h, j, n0 = 0, n2 = 0, n8 = 0, mx = 0;
        double se = 0, psnr;

        if (!t->used || !t->drawn)
            continue;
        if (t->depth) {     /* Z: exact words, counted only */
            int nz = 0;

            t->drawn = 0;
            gsgl_read_rect32(t->bp, t->bw, t->psm, 0, 0, t->w, t->h, a);
            gs_read_rect32(t->bp, t->bw, t->psm, 0, 0, t->w, t->h, b);
            for (j = 0; j < t->w * t->h; j++)
                nz += (a[j] & 0xFFFFFF) != (b[j] & 0xFFFFFF);
            if (nz)
                printf("present %u: depth bp %u: %d of %d values differ\n", present, t->bp, nz, t->w * t->h);
            if (nz && getenv("XENO_REPLAY_DIFF_DIR") && !getenv("XENO_REPLAY_DIFF_AT") && dumps < 30) {
                char path[1024];
                FILE *f;
                int x, y;

                snprintf(path, sizeof(path), "%s/z_%05u_bp%u.pgm", getenv("XENO_REPLAY_DIFF_DIR"), present, t->bp);
                if ((f = fopen(path, "wb")) != NULL) {
                    fprintf(f, "P5\n%d %d\n255\n", t->w * 2, t->h);
                    for (y = 0; y < t->h; y++)
                        for (x = 0; x < t->w * 2; x++) {
                            uint32_t z = x < t->w ? b[y * t->w + x] : a[y * t->w + x - t->w];
                            fputc((int)((z >> 12) & 255), f);
                        }
                    fclose(f);
                    dumps++;
                }
            }
            continue;
        }
        t->drawn = 0;
        w = t->w;
        h = t->h;
        gsgl_read_rect32(t->bp, t->bw, t->psm, 0, 0, w, h, a);
        gs_read_rect32(t->bp, t->bw, t->psm, 0, 0, w, h, b);
        for (j = 0; j < w * h; j++) {
            int c, d = 0;

            if (a[j] == b[j])
                continue;
            for (c = 0; c < 24; c += 8) {
                int e = abs((int)((a[j] >> c) & 255) - (int)((b[j] >> c) & 255));
                if (e > d)
                    d = e;
                se += e * e;
            }
            n0 += d > 0;
            n2 += d > 2;
            n8 += d > 8;
            if (d > mx)
                mx = d;
        }
        psnr = se ? 10 * log10(255.0 * 255.0 * 3 * w * h / se) : 99;
        if (psnr < *min_psnr)
            *min_psnr = psnr;
        *px += (unsigned long long)w * h;
        *bad8 += n8;
        nt++;
        if (n0)
            printf("present %u: target bp %u bw %u psm %02x %dx%d: %d px differ, %d by >2, %d by >8, max %d, PSNR %.1f dB\n",
                   present, t->bp, t->bw, t->psm, w, h, n0, n2, n8, mx, psnr);
        if (getenv("XENO_REPLAY_DIFF_DIR") && n8 * 1000 > w * h &&
            (getenv("XENO_REPLAY_DIFF_AT") ? present == (unsigned)atoi(getenv("XENO_REPLAY_DIFF_AT")) : dumps < 30)) {
            char path[1024];
            FILE *f;
            int x, y;

            snprintf(path, sizeof(path), "%s/diff_%05u_bp%u.ppm", getenv("XENO_REPLAY_DIFF_DIR"), present, t->bp);
            if ((f = fopen(path, "wb")) != NULL) {
                fprintf(f, "P6\n%d %d\n255\n", w * 3, h);
                for (y = 0; y < h; y++)
                    for (x = 0; x < w * 3; x++) {
                        uint32_t p = x < w ? b[y * w + x] : x < 2 * w ? a[y * w + x - w] : 0;
                        unsigned char rgb[3];
                        int c;

                        for (c = 0; c < 3; c++) {
                            if (x >= 2 * w) {
                                int e = abs((int)((a[y * w + x - 2 * w] >> (c * 8)) & 255) - (int)((b[y * w + x - 2 * w] >> (c * 8)) & 255)) * 8;
                                rgb[c] = (unsigned char)(e > 255 ? 255 : e);
                            } else {
                                rgb[c] = (unsigned char)(p >> (c * 8));
                            }
                        }
                        fwrite(rgb, 1, 3, f);
                    }
                fclose(f);
                dumps++;
            }
        }
    }
    return nt;
}

void gsgl_report(void)
{
    int k;

    fprintf(stderr, "gsgl: batches %u, resolves %u, reloads %u, targets made %u, own-frame snapshots %u\n", gsgl_dstat[0], gsgl_dstat[1], gsgl_dstat[2], gsgl_dstat[3], gsgl_dstat[5]);
    for (k = 0; k < U_COUNT; k++)
        if (gsgl_unsup[k])
            fprintf(stderr, "gsgl: approximated/unsupported: %s x%u\n", gsgl_unsup_name[k], gsgl_unsup[k]);
}

/* ==================================================================== */
/* Presenting from the GPU (a window, XENO_PC_RENDERER=gl).              */
/*                                                                       */
/* The window gets its own GL context, sharing objects with the GS's.    */
/* At each flip the GIF thread copies the shown rectangle of the target  */
/* (gl_scale x the GS size) into one of GP_N frame textures behind a     */
/* fence (gp_publish); the window thread draws the newest one, scaled to */
/* the window, and swaps. No frame passes through the CPU. A rectangle   */
/* no target holds (memory written by uploads) falls back to the 1x      */
/* readback (gsgl_present_snapshot). Movies are drawn from pc_movie.c.   */
/* ==================================================================== */


static const char *gp_vs =
    "#version 430\n"
    "uniform vec4 r;\n"         /* texture rectangle used (0..1) */
    "out vec2 v_t;\n"
    "void main() { vec2 p = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));\n"
    "  v_t = vec2(p.x * r.z, p.y * r.w); gl_Position = vec4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0); }\n";
static const char *gp_fs =
    "#version 430\n"
    "in vec2 v_t; layout(binding = 0) uniform sampler2D t; out vec4 o;\n"
    "void main() { o = vec4(texture(t, v_t).rgb, 1.0); }\n";

/* Window thread, in pc_video_init, with the GS context current here (just
 * made by gsgl_context): a context for win sharing its objects. On success it
 * is current on this thread and the GS context is free for the GIF thread. */
static void *gp_thread(void *arg);

int gsgl_present_init(SDL_Window *win, int snapshots)
{
    if (!gl_ctx_ready)
        return 0;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 1);
    gp_ctx = SDL_GL_CreateContext(win);
    SDL_GL_ResetAttributes();
    if (!gp_ctx) {
        pc_log("gsgl: no window context sharing the GS's (%s): frames go through the CPU", SDL_GetError());
        SDL_GL_MakeCurrent(gl_win, gl_ctx);
        return 0;
    }
    SDL_GL_MakeCurrent(win, gp_ctx);
    {
        const char *vs[1] = { gp_vs }, *fs[1] = { gp_fs };

        gp_prog = gl_link(gl_shader(GL_VERTEX_SHADER, vs, 1, "present vs"), gl_shader(GL_FRAGMENT_SHADER, fs, 1, "present fs"), "present");
    }
    gp_uloc = GL(glGetUniformLocation)(gp_prog, "r");
    GL(glGenVertexArrays)(1, &gp_vao);
    gp_win = win;
    gp_snap_wanted = snapshots;
    /* the context moves to the present thread, which swaps with vsync */
    SDL_GL_MakeCurrent(win, NULL);
    {
        pthread_t t;

        if (pthread_create(&t, NULL, gp_thread, NULL) != 0) {
            pc_log("gsgl: cannot start the present thread");
            SDL_GL_MakeCurrent(gl_win, gl_ctx);
            return 0;
        }
        pthread_detach(t);
    }
    __atomic_store_n(&gp_on, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&gl_ctx_tried, 1, __ATOMIC_RELEASE);  /* the GS context is not current here any more */
    pc_log("gsgl: the window shows the GPU's frames");
    return 1;
}

/* GIF thread (gsgl_read_async): the shown rectangle into a frame texture.
 * 0 if no current target holds it. */
static int gp_publish(uint32_t bp, uint32_t bw, uint32_t psm, int x0, int y0, int w, int h)
{
    int i, k, ok = -1, s = gl_scale;
    uint32_t p, p0, p1;
    GlTarget *t;

    for (i = 0; i < GL_MAXT; i++)
        if (tg[i].used && !tg[i].depth && tg[i].bp == bp && tg[i].bw == bw && !tg[i].stale &&
            (tg[i].psm == psm || ((tg[i].psm == PSMCT32 || tg[i].psm == PSMCT24) && (psm == PSMCT32 || psm == PSMCT24))))
            break;
    if (i == GL_MAXT)
        return 0;
    t = &tg[i];
    if (x0 >= t->w || y0 >= t->h)
        return 0;
    if (w > t->w - x0)
        w = t->w - x0;
    if (h > t->h - y0)
        h = t->h - y0;
    page_rows(bp, bw, psm, y0, y0 + h - 1, &p0, &p1);
    for (p = p0; p <= p1 && p < NPAGES; p++)
        if (pg_owner[p] >= 0 && pg_owner[p] != i)
            return 0;
    pthread_mutex_lock(&gp_lock);
    for (k = 0; k < GP_N; k++)
        if (k != gp_ready && k != gp_inuse) {
            ok = k;
            break;
        }
    pthread_mutex_unlock(&gp_lock);
    if (ok < 0)
        return 0;
    k = ok;
    if (gp[k].used) {           /* the window's last draw from it (a GPU-side wait) */
        GL(glWaitSync)(gp[k].used, 0, GL_TIMEOUT_IGNORED);
        GL(glDeleteSync)(gp[k].used);
        gp[k].used = 0;
    }
    if (gp[k].made) {
        GL(glDeleteSync)(gp[k].made);
        gp[k].made = 0;
    }
    if (gp[k].tw < w * s || gp[k].th < h * s) {
        if (gp[k].tex)
            GL(glDeleteTextures)(1, &gp[k].tex);
        gp[k].tw = 1024 * s > w * s ? 1024 * s : w * s;
        gp[k].th = h * s;
        if (gp[k].th < 512 * s)
            gp[k].th = 512 * s;
        GL(glGenTextures)(1, &gp[k].tex);
        GL(glBindTexture)(GL_TEXTURE_2D, gp[k].tex);
        GL(glTexStorage2D)(GL_TEXTURE_2D, 1, GL_RGBA8, gp[k].tw, gp[k].th);
        GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        GL(glBindTexture)(GL_TEXTURE_2D, 0);
    }
    GL(glCopyImageSubData)(t->tex, GL_TEXTURE_2D, 0, x0 * s, y0 * s, 0, gp[k].tex, GL_TEXTURE_2D, 0, 0, 0, 0, w * s, h * s, 1);
    gp[k].w = w * s;
    gp[k].h = h * s;
    gp[k].made = GL(glFenceSync)(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    GL(glFlush)();
    pthread_mutex_lock(&gp_lock);
    gp_ready = k;
    pthread_mutex_unlock(&gp_lock);
    return 1;
}

static void gp_upload(GLuint *tex, int *tw, int *th, const void *rgba, int w, int h)
{
    if (!*tex || *tw != w || *th != h) {
        if (*tex)
            GL(glDeleteTextures)(1, tex);
        GL(glGenTextures)(1, tex);
        GL(glBindTexture)(GL_TEXTURE_2D, *tex);
        GL(glTexStorage2D)(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
        GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        *tw = w;
        *th = h;
    }
    GL(glBindTexture)(GL_TEXTURE_2D, *tex);
    GL(glTexSubImage2D)(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    GL(glBindTexture)(GL_TEXTURE_2D, 0);
}

/* Present thread <- window thread: the newest 1x snapshot, the aspect, and
 * a kick per vsync of the game's clock. */
static pthread_mutex_t gp_mlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gp_mcond = PTHREAD_COND_INITIALIZER;
static unsigned int gp_kick;
static double gp_aspect = 4.0 / 3.0;
static uint32_t *gp_snap;
static int gp_snap_w, gp_snap_h, gp_snap_new;

/* Window thread: a new 1x snapshot (shown while no frame texture is). */
void gsgl_present_snapshot(const uint32_t *rgba, int w, int h)
{
    if (!gp_on || w <= 0 || h <= 0)
        return;
    pthread_mutex_lock(&gp_mlock);
    if (gp_snap_w * gp_snap_h < w * h) {
        free(gp_snap);
        gp_snap = malloc((size_t)w * h * 4);
    }
    if (gp_snap) {
        memcpy(gp_snap, rgba, (size_t)w * h * 4);
        gp_snap_w = w;
        gp_snap_h = h;
        gp_snap_new = 1;
    }
    pthread_mutex_unlock(&gp_mlock);
}

/* pc_movie_take's callback: the movie frame changed */
static void gp_movie_upload(const uint8_t *rgba, int w, int h)
{
    gp_upload(&gp_mtex, &gp_mw, &gp_mh, rgba, w, h);
}

/* Window thread, every vsync of the game's clock: wake the present thread. */
void gsgl_present_draw(double aspect)
{
    if (!gp_on)
        return;
    pthread_mutex_lock(&gp_mlock);
    gp_aspect = aspect;
    gp_kick++;
    pthread_cond_signal(&gp_mcond);
    pthread_mutex_unlock(&gp_mlock);
}

/* Present thread: draws the newest frame (or the movie playing) letterboxed
 * to aspect (width / height) and swaps. */
static void gp_draw(double aspect)
{
    /* weak: gsreplay links this file without pc_movie.c */
    extern int pc_movie_take(void (*upload)(const uint8_t *, int, int), double *aspect) __attribute__((weak));
    GLuint tex = 0;
    float r[4] = { 0, 0, 1, 1 };
    double movie_aspect = 0, a = aspect;
    int k, dw, dh, vw, vh;

    if (!gp_on)
        return;
    if (pc_movie_take && pc_movie_take(gp_movie_upload, &movie_aspect) && gp_mtex) {
        tex = gp_mtex;
        a = movie_aspect;
        k = -1;
    } else {
        pthread_mutex_lock(&gp_lock);
        k = gp_ready;
        gp_inuse = k;
        pthread_mutex_unlock(&gp_lock);
        if (k >= 0) {
            if (gp[k].made)
                GL(glWaitSync)(gp[k].made, 0, GL_TIMEOUT_IGNORED);
            tex = gp[k].tex;
            r[2] = (float)gp[k].w / gp[k].tw;
            r[3] = (float)gp[k].h / gp[k].th;
        } else if (gp_stex) {
            tex = gp_stex;
        }
    }
    SDL_GL_GetDrawableSize(gp_win, &dw, &dh);
    GL(glBindFramebuffer)(GL_FRAMEBUFFER, 0);
    GL(glDisable)(GL_SCISSOR_TEST);
    GL(glDisable)(GL_DEPTH_TEST);
    GL(glDisable)(GL_BLEND);
    GL(glColorMask)(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    GL(glViewport)(0, 0, dw, dh);
    GL(glClearColor)(0, 0, 0, 1);
    GL(glClear)(GL_COLOR_BUFFER_BIT);
    if (tex && dw > 0 && dh > 0) {
        vw = dw;
        vh = (int)(dw / a + 0.5);
        if (vh > dh) {
            vh = dh;
            vw = (int)(dh * a + 0.5);
        }
        GL(glViewport)((dw - vw) / 2, (dh - vh) / 2, vw, vh);
        GL(glUseProgram)(gp_prog);
        GL(glUniform4fv)(gp_uloc, 1, r);
        GL(glActiveTexture)(GL_TEXTURE0);
        GL(glBindTexture)(GL_TEXTURE_2D, tex);
        GL(glBindVertexArray)(gp_vao);
        GL(glDrawArrays)(GL_TRIANGLE_STRIP, 0, 4);
        GL(glBindTexture)(GL_TEXTURE_2D, 0);
        if (k >= 0) {
            if (gp[k].used)
                GL(glDeleteSync)(gp[k].used);
            gp[k].used = GL(glFenceSync)(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        }
    }
    SDL_GL_SwapWindow(gp_win);
}

/* The present thread owns the window's context and swaps with vsync (swap
 * interval 1; XENO_PC_NO_VSYNC=1: 0), so the picture never tears. The game
 * keeps its own clock on the window thread: each of its vsyncs only kicks
 * this thread, which shows the newest finished frame at the display's next
 * refresh (a game frame lasts two 60 Hz refreshes). */
static void *gp_thread(void *arg)
{
    unsigned int seen = 0;
    int vsync = !(getenv("XENO_PC_NO_VSYNC") && *getenv("XENO_PC_NO_VSYNC") == '1');

    (void)arg;
    if (SDL_GL_MakeCurrent(gp_win, gp_ctx) != 0) {
        pc_log("gsgl: present thread: %s", SDL_GetError());
        return NULL;
    }
    if (SDL_GL_SetSwapInterval(vsync ? 1 : 0) != 0)
        pc_log("gsgl: swap interval %d refused (%s): the picture may tear", vsync, SDL_GetError());
    pc_log("gsgl: presenting %s vsync", vsync ? "with" : "without");
    for (;;) {
        double a;

        pthread_mutex_lock(&gp_mlock);
        if (gp_kick == seen) {
            struct timespec until;

            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 100000000;     /* redraw now and then anyway (resizes) */
            if (until.tv_nsec >= 1000000000) {
                until.tv_sec++;
                until.tv_nsec -= 1000000000;
            }
            while (gp_kick == seen)
                if (pthread_cond_timedwait(&gp_mcond, &gp_mlock, &until) != 0)
                    break;
        }
        seen = gp_kick;
        a = gp_aspect;
        if (gp_snap_new) {
            gp_upload(&gp_stex, &gp_sw, &gp_sh, gp_snap, gp_snap_w, gp_snap_h);
            gp_snap_new = 0;
        }
        pthread_mutex_unlock(&gp_mlock);
        gp_draw(a);
    }
    return NULL;
}
