/* Meat Boy Character Creator: paint / recolor a character's texture atlas (*.tp)
   and export it as a mod pack for the runtime's loose RomFS overlay (mods/).
   A .tp file is a 21-byte header (count, header size, PNG size, width, height,
   flags) followed by a PNG texture atlas. Editing pixels never changes the
   atlas layout, so the exported .tp drops straight into <game>_data/mods/<pack>/
   mirroring the romfs path and the game picks it up with no code changes. */
#include <SDL.h>
#include <zlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <math.h>
#include "font8x8.h"

typedef uint8_t u8; typedef uint32_t u32;
#define WINW 1180
#define WINH 760
#define VP_X 16
#define VP_Y 52
#define VP_W 770
#define VP_H 470

static SDL_Window* win;
static SDL_Renderer* ren;
static SDL_Surface* img;          /* RGBA8888 atlas pixels */
static SDL_Texture* tex;
static int tex_w, tex_h;
static char tp_path[1024], tp_dir[1024], tp_file[256];
static u8 tp_hdr[21];
static char romfs_root[1024];
static char status[256] = "drag a .tp file here, or press F2/F3 for another character";

static double g_scale = 1, g_ox, g_oy;   /* atlas origin on screen + scale (fit * zoom) */
static double g_zoom = 1;
static int g_tool = 1;                    /* 0 pick, 1 swap, 2 bucket, 3 brush, 4 hue */
static u8 cur_r=214, cur_g=48, cur_b=60, cur_a=255;
static u8 from_r, from_g, from_b, from_a;
static int have_from;
static int tol = 12, brush = 2, comp_sel = 0;
static int mouse_down, panning;
static int pan_sx, pan_sy; static double pan_ox0, pan_oy0;
static int dirty_tex = 1, quit_req;

static SDL_Surface* undo_stack[10];
static int undo_n;

static u8* slurp(const char* path, size_t* len);   /* defined with the file helpers below */

/* character props (.props next to the atlas in CharProps/): fixed float struct after a u32 header.
   Field meanings inferred from cross-character comparison (runman speed spike at 0, etc);
   labels marked below, verify in game before trusting idx1 = jump velocity. */
static u8* props_data;
static size_t props_len;
static int props_count, props_dirty, props_sel, props_view0;   /* view0 = first visible field (panel pages over all 91) */
static const char* field_names[11] = {
  "Run speed (0)", "Jump velocity (1)", "Gravity (2)", "Gravity B? (3)", "Gravity C? (4)",
  "Air factor (5)", "Field 6", "Max fall speed (7)", "Scale (8)", "Width? (9)", "Height? (10)"
};
static float props_get(int i){
  float v; memcpy(&v, props_data + 4 + i*4, 4); return v;
}
static void props_set(int i, float v){
  memcpy(props_data + 4 + i*4, &v, 4);
  props_dirty = 1;
}
static void props_free(void){ free(props_data); props_data = NULL; props_len = 0; props_count = 0; props_dirty = 0; props_sel = 0; props_view0 = 0; }

/* sprite rects from <char>_coords.itx: records of 5 floats (x, y, w, h normalized; rot, pi/2 = stored rotated) */
typedef struct { int x, y, w, h, idx; float rot; } Sprite;
static Sprite* sprites;
static int spr_count, spr_sel = -1, spr_scroll;
static int view_sprites, show_outlines = 1;

/* ability presets (toggle: apply donor fields with backup/restore, loud visual state) */
static int dj_on, tim_on;
static u8 *dj_backup, *tim_backup;
static char banner[160];
static Uint32 banner_until;
static SDL_Color banner_col = {255,170,60,255};
static int field_in_set(int f, const int* set, int n){ for(int i=0;i<n;i++) if(set[i]==f) return 1; return 0; }
static void props_load_for_current(void){
  props_free();
  free(dj_backup); dj_backup = NULL; free(tim_backup); tim_backup = NULL; dj_on = tim_on = 0; banner[0] = 0;
  if(!romfs_root[0] || !tp_file[0]) return;
  char base[256];
  snprintf(base, sizeof base, "%.*s", (int)strlen(tp_file)-3, tp_file);
  char p[1300];
  snprintf(p, sizeof p, "%s/gamedata_files/CharProps/%s.props", romfs_root, base);
  size_t len;
  u8* d = slurp(p, &len);
  if(!d || len < 8){ free(d); return; }
  props_data = d; props_len = len;
  props_count = (int)((len - 4) / 4);
  if(props_count > 91) props_count = 91;
}

/* ---------------------------------------------------------------- text (font8x8, scale 2) */
static void draw_text(int x, int y, const char* s, SDL_Color c, int sc){
  SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, 255);
  int cx = x;
  for(int i=0; s[i]; i++){
    unsigned char ch = (unsigned char)s[i];
    if(ch=='\n'){ y += 16*sc; cx = x; continue; }
    const unsigned char* g = font8x8_basic[ch & 0x7F];
    for(int r=0;r<8;r++) for(int b=0;b<8;b++) if(g[r] & (1<<b)){
      SDL_Rect rc = { cx + b*sc, y + r*sc, sc, sc };
      SDL_RenderFillRect(ren, &rc);
    }
    cx += 8*sc;
  }
}
static void rect(int x, int y, int w, int h, SDL_Color c){
  SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, 255);
  SDL_Rect rc = { x, y, w, h };
  SDL_RenderFillRect(ren, &rc);
}
static void frame_rect(int x, int y, int w, int h, SDL_Color c){
  SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, 255);
  SDL_Rect rc = { x, y, w, h };
  SDL_RenderDrawRect(ren, &rc);
}
static const SDL_Color C_WHITE = {235,235,235,255}, C_DIM = {150,160,170,255}, C_ACC = {120,205,240,255}, C_PANEL = {28,33,44,255};

/* ---------------------------------------------------------------- file helpers */
static u8* slurp(const char* path, size_t* len){
  FILE* f = fopen(path, "rb");
  if(!f) return NULL;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  u8* d = malloc(n ? n : 1);
  if(!d || (n && fread(d, 1, n, f) != (size_t)n)){ fclose(f); free(d); return NULL; }
  fclose(f);
  *len = (size_t)n;
  return d;
}
static int spit(const char* path, const u8* d, size_t len){
  /* create parent dirs along the way (mkdir -p for the full path) */
  char tmp[1200];
  snprintf(tmp, sizeof tmp, "%s", path);
  for(char* p = tmp + 1; *p; p++){
    if(*p=='/'){ *p = 0; mkdir(tmp, 0755); *p = '/'; }
  }
  FILE* f = fopen(path, "wb");
  if(!f) return -1;
  int ok = fwrite(d, 1, len, f) == len;
  fclose(f);
  return ok ? 0 : -1;
}
static void set_status(const char* fmt, ...){
  va_list ap; va_start(ap, fmt);
  vsnprintf(status, sizeof status, fmt, ap);
  va_end(ap);
}

/* ---------------------------------------------------------------- PNG codec (8-bit, non-interlaced) */
static u32 rd_be32(const u8* p){ return ((u32)p[0]<<24)|((u32)p[1]<<16)|((u32)p[2]<<8)|p[3]; }
static void wr_be32(u8* p, u32 v){ p[0]=v>>24; p[1]=v>>16; p[2]=v>>8; p[3]=v; }

static int png_decode(const u8* data, size_t len, SDL_Surface** out){
  if(len < 8 || memcmp(data, "\x89PNG\r\n\x1a\n", 8)) return -1;
  int w=0, h=0, depth=0, ctype=0, interlace=0;
  u8 pal[256][3]; int npal=0;
  u8 trns_a[256]; int have_trns=0;
  u8* idat = NULL; size_t idat_len = 0, idat_cap = 0;
  for(size_t o = 8; o + 12 <= len;){
    u32 clen = rd_be32(data+o);
    const u8* type = data+o+4;
    if(o + 12 + clen > len) break;
    const u8* cd = data+o+8;
    if(!memcmp(type, "IHDR", 4) && clen >= 13){
      w = rd_be32(cd); h = rd_be32(cd+4); depth = cd[8]; ctype = cd[9]; interlace = cd[12];
    } else if(!memcmp(type, "PLTE", 4)){
      npal = clen/3 < 256 ? (int)(clen/3) : 256;
      memcpy(pal, cd, npal*3);
    } else if(!memcmp(type, "tRNS", 4)){
      have_trns = 1;
      memset(trns_a, 255, sizeof trns_a);
      memcpy(trns_a, cd, clen < 256 ? clen : 256);
    } else if(!memcmp(type, "IDAT", 4)){
      if(idat_len + clen > idat_cap){ idat_cap = (idat_len + clen) * 2 + 65536; idat = realloc(idat, idat_cap); }
      memcpy(idat + idat_len, cd, clen); idat_len += clen;
    } else if(!memcmp(type, "IEND", 4)){
      break;
    }
    o += 12 + clen;
  }
  if(!w || !h || interlace || (depth != 8 && depth != 16)){ free(idat); return -1; }
  int ch = (ctype==6?4 : ctype==2?3 : ctype==3?1 : ctype==0?1 : ctype==4?2 : 0);
  if(!ch){ free(idat); return -1; }
  int bpp = ch * (depth/8);
  size_t need = (size_t)h * (1 + (size_t)w * bpp);
  u8* raw = malloc(need);
  if(!raw){ free(idat); return -1; }
  uLongf dstlen = need;
  int zr = uncompress(raw, &dstlen, idat, idat_len);
  free(idat);
  if(zr != Z_OK){ free(raw); return -1; }
  SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ABGR8888);   /* memory order R,G,B,A on LE */
  if(!s){ free(raw); return -1; }
  SDL_LockSurface(s);
  static u8 prevline[1<<16];
  memset(prevline, 0, sizeof prevline);   /* reconstructed row above (filters reference this, not the filtered bytes) */
  size_t stride = 1 + (size_t)w * bpp;
  for(int y=0;y<h;y++){
    const u8* row = raw + (size_t)y * stride;
    u8 ft = row[0];
    const u8* src = row + 1;
    u8* dstrow = (u8*)s->pixels + (size_t)y * s->pitch;
    /* unfilter per byte into a scratch line; "up" = previous reconstructed row */
    static u8 linebuf[1<<16];
    if((size_t)w * bpp > sizeof linebuf){ SDL_UnlockSurface(s); SDL_FreeSurface(s); free(raw); return -1; }
    for(size_t i=0;i<(size_t)w*bpp;i++){
      int a = i >= (size_t)bpp ? linebuf[i-bpp] : 0;
      int b = y ? prevline[i] : 0;
      int c = (y && i >= (size_t)bpp) ? prevline[i-bpp] : 0;
      int v = src[i];
      switch(ft){
        case 0: break;
        case 1: v += a; break;
        case 2: v += b; break;
        case 3: v += (a + b) / 2; break;
        case 4: {
          int p = a + b - c, pa = abs(p-a), pb = abs(p-b), pc = abs(p-c);
          v += (pa<=pb && pa<=pc) ? a : (pb<=pc ? b : c);
          break; }
        default: v = src[i]; break;
      }
      linebuf[i] = (u8)v;
    }
    int step = depth/8;
    for(int x=0;x<w;x++){
      const u8* px = linebuf + (size_t)x * bpp;
      u8 r=0,g=0,b=0,a=255;
      if(ctype==6){ r=px[0]; g=px[step]; b=px[2*step]; a=px[3*step]; }
      else if(ctype==2){ r=px[0]; g=px[step]; b=px[2*step]; }
      else if(ctype==3){ int idx=px[0]; if(idx<npal){ r=pal[idx][0]; g=pal[idx][1]; b=pal[idx][2]; } if(have_trns) a=trns_a[idx]; }
      else if(ctype==0){ r=g=b=px[0]; }
      else if(ctype==4){ r=g=b=px[0]; a=px[step]; }
      u8* d = dstrow + (size_t)x*4;
      d[0]=r; d[1]=g; d[2]=b; d[3]=a;
    }
    memcpy(prevline, linebuf, (size_t)w * bpp);
  }
  SDL_UnlockSurface(s);
  free(raw);
  *out = s;
  return 0;
}

static int png_encode(SDL_Surface* s, u8** out, size_t* outlen){
  int w = s->w, h = s->h;
  size_t rawlen = (size_t)h * (1 + (size_t)w*4);
  u8* raw = malloc(rawlen);
  if(!raw) return -1;
  SDL_LockSurface(s);
  /* Paeth-filter every row, like the original atlases: the game's PNG loader
     stalls on filter-0 rows / single huge IDATs, Paeth + 8192-byte IDATs is what it expects */
  for(int y=0;y<h;y++){
    u8* dst = raw + (size_t)y*(1+(size_t)w*4);
    dst[0] = 4;
    const u8* src = (const u8*)s->pixels + (size_t)y * s->pitch;
    const u8* up = y ? src - s->pitch : NULL;
    for(size_t i=0;i<(size_t)w*4;i++){
      int a = i>=4 ? src[i-4] : 0;
      int b = up ? up[i] : 0;
      int c = (up && i>=4) ? up[i-4] : 0;
      int p = a + b - c, pa = abs(p-a), pb = abs(p-b), pc = abs(p-c);
      int pred = (pa<=pb && pa<=pc) ? a : (pb<=pc ? b : c);
      dst[1+i] = (u8)(src[i] - pred);
    }
  }
  SDL_UnlockSurface(s);
  uLongf clen = compressBound(rawlen);
  u8* comp = malloc(clen);
  if(compress2(comp, &clen, raw, rawlen, 6) != Z_OK){ free(raw); free(comp); return -1; }
  free(raw);
  size_t nchunks = (size_t)((clen + 8191) / 8192);
  size_t total = 8 + 25 + nchunks*12 + clen + 12;
  u8* o = malloc(total);
  u8* p = o;
  memcpy(p, "\x89PNG\r\n\x1a\n", 8); p += 8;
  wr_be32(p, 13); memcpy(p+4, "IHDR", 4);
  wr_be32(p+8, w); wr_be32(p+12, h);
  p[16]=8; p[17]=6; p[18]=0; p[19]=0; p[20]=0;
  wr_be32(p+21, (u32)crc32(crc32(0, (Bytef*)"IHDR", 4), p+8, 13));   /* CRC over type + 13 data bytes (not 17!) */
  p += 25;
  for(uLongf off=0; off<clen; off+=8192){
    uLongf n = clen-off > 8192 ? 8192 : clen-off;
    wr_be32(p, (u32)n); memcpy(p+4, "IDAT", 4);
    memcpy(p+8, comp+off, (size_t)n);
    wr_be32(p+8+n, (u32)crc32(crc32(0, (Bytef*)"IDAT", 4), p+8, (uInt)n));
    p += 12 + n;
  }
  free(comp);
  wr_be32(p, 0); memcpy(p+4, "IEND", 4);
  wr_be32(p+8, (u32)crc32(0, (Bytef*)"IEND", 4));   /* crc32(crc,NULL,0) returns 0, not the running crc */
  p += 12;
  *out = o; *outlen = (size_t)(p - o);
  return 0;
}

/* ---------------------------------------------------------------- tp load / save */
static int tp_load(const char* path){
  size_t len;
  u8* d = slurp(path, &len);
  if(!d) return -1;
  const u8* png = NULL;
  for(size_t i=0;i+4<=len;i++) if(!memcmp(d+i, "\x89PNG", 4)){ png = d+i; break; }
  if(!png){ free(d); return -1; }
  size_t hdrlen = (size_t)(png - d);
  if(hdrlen > sizeof tp_hdr) hdrlen = sizeof tp_hdr;
  memset(tp_hdr, 0, sizeof tp_hdr);
  memcpy(tp_hdr, d, hdrlen);
  SDL_Surface* s = NULL;
  if(png_decode(png, len - (size_t)(png - d), &s)){ free(d); return -1; }
  free(d);
  if(img) SDL_FreeSurface(img);
  img = s;
  if(SDL_ISPIXELFORMAT_ALPHA(tex_w ? img->format->format : 0)){}
  /* normalize to RGBA8888 (decoder already emits it) */
  snprintf(tp_path, sizeof tp_path, "%s", path);
  const char* sl = strrchr(path, '/');
  snprintf(tp_file, sizeof tp_file, "%s", sl ? sl+1 : path);
  snprintf(tp_dir, sizeof tp_dir, "%s", path);
  if(sl) tp_dir[sl - path] = 0; else tp_dir[0] = '.';
  /* romfs root: strip /gamedata_files/... */
  romfs_root[0] = 0;
  const char* m = strstr(path, "/gamedata_files/");
  if(m) snprintf(romfs_root, sizeof romfs_root, "%.*s", (int)(m - path), path);
  if(tex) SDL_DestroyTexture(tex);
  tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, img->w, img->h);
  SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
  tex_w = img->w; tex_h = img->h;
  dirty_tex = 1;
  undo_n = 0;
  props_load_for_current();
  /* load sprite rects (.itx next to the atlas) */
  free(sprites); sprites = NULL; spr_count = 0; spr_sel = -1; spr_scroll = 0;
  { char base[256], ip[1300];
    snprintf(base, sizeof base, "%.*s", (int)strlen(tp_file)-3, tp_file);
    snprintf(ip, sizeof ip, "%s/%s_coords.itx", tp_dir, base);
    size_t ilen; u8* idata = slurp(ip, &ilen);
    if(idata && img){
      int n = (int)(ilen / 20);
      sprites = malloc(sizeof(Sprite) * (n ? n : 1));
      for(int i=0;i<n;i++){
        float v[5]; memcpy(v, idata + i*20, 20);
        sprites[spr_count].x = (int)(v[0] * img->w + 0.5f);
        sprites[spr_count].y = (int)(v[1] * img->h + 0.5f);
        sprites[spr_count].w = (int)(v[2] * img->w + 0.5f);
        sprites[spr_count].h = (int)(v[3] * img->h + 0.5f);
        sprites[spr_count].idx = i;
        sprites[spr_count].rot = v[4];
        spr_count++;
      }
      fprintf(stderr, "creator: %d sprites from %s\n", spr_count, ip);
    }
    free(idata);
  }
  /* fit view */
  g_zoom = 1;
  double fit = VP_W/(double)img->w < VP_H/(double)img->h ? VP_W/(double)img->w : VP_H/(double)img->h;
  g_scale = fit;
  g_ox = VP_X + (VP_W - img->w * g_scale) / 2;
  g_oy = VP_Y + (VP_H - img->h * g_scale) / 2;
  return 0;
}

static void push_undo(void){
  if(undo_n >= 10){ SDL_FreeSurface(undo_stack[0]); memmove(&undo_stack[0], &undo_stack[1], sizeof(SDL_Surface*)*9); undo_n = 9; }
  undo_stack[undo_n++] = SDL_DuplicateSurface(img);
}
static void do_undo(void){
  if(!undo_n) return;
  SDL_FreeSurface(img);
  img = undo_stack[--undo_n];
  dirty_tex = 1;
  set_status("undone");
}

static void makedirs_for(const char* path){
  char tmp[1200];
  snprintf(tmp, sizeof tmp, "%s", path);
  for(char* p = tmp + 1; *p; p++) if(*p=='/'){ *p = 0; mkdir(tmp, 0755); *p = '/'; }
}

/* romfs-relative path of the current tp ("gamedata_files/pc/Animations/x.tp") */
static void tp_rel(char* out, size_t n){
  const char* m = strstr(tp_path, "/gamedata_files/");
  if(m) snprintf(out, n, "%s", m+1);
  else snprintf(out, n, "gamedata_files/pc/Animations/%s", tp_file);
}

static int tp_save_bytes(u8** out, size_t* outlen){
  u8* png; size_t pnglen;
  if(png_encode(img, &png, &pnglen)) return -1;
  if(tp_hdr[1] == 0 && tp_hdr[2] == 0 && tp_hdr[3] == 0){ /* no header captured: synthesize */
    memset(tp_hdr, 0, sizeof tp_hdr);
    tp_hdr[0] = 1; tp_hdr[1] = 21;
  }
  *outlen = 21 + pnglen;
  u8* o = malloc(*outlen);
  memcpy(o, tp_hdr, 21);
  o[8] = pnglen & 0xFF; o[9] = (pnglen>>8) & 0xFF; o[10] = (pnglen>>16) & 0xFF; o[11] = (pnglen>>24) & 0xFF;
  memcpy(o+21, png, pnglen);
  free(png);
  *out = o;
  return 0;
}

static int export_pack(const char* pack_root){
  u8* bytes; size_t len;
  if(tp_save_bytes(&bytes, &len)) return -1;
  char rel[512], dest[1400];
  tp_rel(rel, sizeof rel);
  snprintf(dest, sizeof dest, "%s/%s", pack_root, rel);
  makedirs_for(dest);
  int rc = spit(dest, bytes, len);
  free(bytes);
  if(rc == 0 && props_data && props_dirty){
    char base[256], pdest[1300];
    snprintf(base, sizeof base, "%.*s", (int)strlen(tp_file)-3, tp_file);
    snprintf(pdest, sizeof pdest, "%s/gamedata_files/CharProps/%s.props", pack_root, base);
    if(spit(pdest, props_data, props_len) == 0) fprintf(stderr, "creator: also exported edited props %s\n", pdest);
  }
  return rc;
}

/* ---- find the ReMeat install's _data folder(s) automatically ---- */
static int is_game_data_dir(const char* dir){
  char p[1200];
  snprintf(p, sizeof p, "%s/exefs/main.npdm", dir);
  return access(p, 0) == 0;
}
static void add_data_candidate(char list[][1100], int* n, int max, const char* dir){
  if(!dir || !dir[0]) return;
  char rp[1100];
  if(!realpath(dir, rp)) snprintf(rp, sizeof rp, "%s", dir);
  if(!is_game_data_dir(rp)) return;
  for(int i=0;i<*n;i++) if(!strcmp(list[i], rp)) return;
  if(*n < max) snprintf(list[(*n)++], 1100, "%s", rp);
}
static void walk_find_data(const char* dir, int depth, char list[][1100], int* n, int max){
  if(depth < 0 || *n >= max) return;
  const char* base = strrchr(dir, '/');
  base = base ? base + 1 : dir;
  if(!strcmp(base, "SuperMeatBoy_data")){ add_data_candidate(list, n, max, dir); return; }
  DIR* d = opendir(dir);
  if(!d) return;
  struct dirent* e;
  while((e = readdir(d)) && *n < max){
    if(e->d_name[0] == '.') continue;
    char sub[1100];
    snprintf(sub, sizeof sub, "%s/%s", dir, e->d_name);
    struct stat st;
    if(stat(sub, &st) == 0 && S_ISDIR(st.st_mode)) walk_find_data(sub, depth - 1, list, n, max);
  }
  closedir(d);
}
static int find_game_data_dirs(char list[][1100], int max){
  int n = 0;
  char buf[1100];
  const char* envv = getenv("MEATBOY_DATA");
  if(envv) add_data_candidate(list, &n, max, envv);
  if(romfs_root[0]){
    snprintf(buf, sizeof buf, "%s/..", romfs_root); add_data_candidate(list, &n, max, buf);   /* romfs sits in _data */
    snprintf(buf, sizeof buf, "%s/../../dist/macos/SuperMeatBoy/SuperMeatBoy_data", romfs_root); add_data_candidate(list, &n, max, buf);
  }
  const char* home = getenv("HOME");
  if(home){
    snprintf(buf, sizeof buf, "%s/Applications/ReMeat.app/Contents/MacOS/SuperMeatBoy_data", home); add_data_candidate(list, &n, max, buf);
    snprintf(buf, sizeof buf, "%s/Projects/ReMeat/dist/package-mac/ReMeat.app/Contents/MacOS/SuperMeatBoy_data", home); add_data_candidate(list, &n, max, buf);
    snprintf(buf, sizeof buf, "%s/Projects/ReMeat/dist/macos/SuperMeatBoy/SuperMeatBoy_data", home); add_data_candidate(list, &n, max, buf);
    snprintf(buf, sizeof buf, "%s/Projects/ReMeat/dist/launcher/SwitchRecomp.app/Contents/Resources/games/SuperMeatBoy/SuperMeatBoy_data", home); add_data_candidate(list, &n, max, buf);
    snprintf(buf, sizeof buf, "%s/Library/Application Support/RecompLauncher", home); walk_find_data(buf, 6, list, &n, max);
    snprintf(buf, sizeof buf, "%s/Projects/ReMeat/dist", home); walk_find_data(buf, 9, list, &n, max);
  }
  add_data_candidate(list, &n, max, "/Applications/ReMeat.app/Contents/MacOS/SuperMeatBoy_data");
  add_data_candidate(list, &n, max, "./SuperMeatBoy_data");
  for(int i=0;i<n;i++) fprintf(stderr, "creator: game data at %s\n", list[i]);
  return n;
}
static int install_mod(void){
  char dirs[16][1100];
  int n = find_game_data_dirs(dirs, 16);
  char base[256];
  snprintf(base, sizeof base, "%.*s", (int)strlen(tp_file)-3, tp_file);   /* strip .tp */
  int ok = 0;
  for(int i=0;i<n;i++){
    char pack[1400];
    snprintf(pack, sizeof pack, "%s/mods/MeatBoyCreator-%s", dirs[i], base);
    if(export_pack(pack) == 0) ok++;
  }
  if(ok) set_status("installed to %d game folder(s), first: %s/mods", ok, dirs[0]);
  else set_status("no ReMeat folder found: use Export, or set MEATBOY_DATA=<SuperMeatBoy_data path>");
  return ok ? 0 : -1;
}

static void scan_chars(void);   /* defined below with the character list */

/* ---- find an extracted game (a romfs with the character atlases) ---- */
static int is_extracted_romfs(const char* dir){
  char p[1300];
  snprintf(p, sizeof p, "%s/gamedata_files/pc/Animations/meatboyanim.tp", dir);
  return access(p, 0) == 0;
}
static void add_rom_candidate(char list[][1100], int* n, int max, const char* dir){
  if(!dir || !dir[0]) return;
  char rp[1100];
  if(!realpath(dir, rp)) snprintf(rp, sizeof rp, "%s", dir);
  if(!is_extracted_romfs(rp)) return;
  for(int i=0;i<*n;i++) if(!strcmp(list[i], rp)) return;
  if(*n < max) snprintf(list[(*n)++], 1100, "%s", rp);
}
static void walk_find_romfs(const char* dir, int depth, char list[][1100], int* n, int max){
  if(depth < 0 || *n >= max) return;
  add_rom_candidate(list, n, max, dir);
  if(*n >= max) return;
  DIR* d = opendir(dir);
  if(!d) return;
  struct dirent* e;
  while((e = readdir(d)) && *n < max){
    if(e->d_name[0] == '.') continue;
    char sub[1100];
    snprintf(sub, sizeof sub, "%s/%s", dir, e->d_name);
    struct stat st;
    if(stat(sub, &st) == 0 && S_ISDIR(st.st_mode)) walk_find_romfs(sub, depth - 1, list, n, max);
  }
  closedir(d);
}
static void creator_extracted_dir(char* out, size_t n){
  const char* e = getenv("CREATOR_EXTRACTED");
  if(e && e[0]){ snprintf(out, n, "%s", e); return; }
#if defined(__APPLE__)
  const char* home = getenv("HOME");
  snprintf(out, n, "%s/Library/Application Support/MeatBoyCharacterCreator/extracted", home ? home : ".");
#else
  snprintf(out, n, "./MeatBoyCreator-extracted");
#endif
}
static int find_extracted_romfs(char* out, size_t n){
  char list[16][1100]; int nc = 0;
  const char* envr = getenv("ROMFS");
  if(envr) add_rom_candidate(list, &nc, 16, envr);
  char exdir[1100];
  creator_extracted_dir(exdir, sizeof exdir);
  { char b[1300]; snprintf(b, sizeof b, "%s/romfs", exdir); add_rom_candidate(list, &nc, 16, b); }
  const char* home = getenv("HOME");
  if(home){
    char b[1300];
    snprintf(b, sizeof b, "%s/Projects/ReMeat/game/romfs", home); add_rom_candidate(list, &nc, 16, b);
    snprintf(b, sizeof b, "%s/Projects/super-meat-boy-recomp/extracted/game/romfs", home); add_rom_candidate(list, &nc, 16, b);
    snprintf(b, sizeof b, "%s/Projects/ReMeat/dist/macos/SuperMeatBoy/SuperMeatBoy_data/romfs", home); add_rom_candidate(list, &nc, 16, b);
    snprintf(b, sizeof b, "%s/Projects/ReMeat/dist/package-mac/ReMeat.app/Contents/MacOS/SuperMeatBoy_data/romfs", home); add_rom_candidate(list, &nc, 16, b);
    snprintf(b, sizeof b, "%s/Projects/ReMeat/dist/launcher/SwitchRecomp.app/Contents/Resources/games/SuperMeatBoy/SuperMeatBoy_data/romfs", home); add_rom_candidate(list, &nc, 16, b);
    snprintf(b, sizeof b, "%s/Applications/ReMeat.app/Contents/MacOS/SuperMeatBoy_data/romfs", home); add_rom_candidate(list, &nc, 16, b);
    snprintf(b, sizeof b, "%s/Library/Application Support/RecompLauncher", home); walk_find_romfs(b, 6, list, &nc, 16);
    snprintf(b, sizeof b, "%s/Projects/ReMeat/dist", home); walk_find_romfs(b, 9, list, &nc, 16);
    snprintf(b, sizeof b, "%s/Projects/ReMeat/game", home); walk_find_romfs(b, 3, list, &nc, 16);
  }
  add_rom_candidate(list, &nc, 16, "/Applications/ReMeat.app/Contents/MacOS/SuperMeatBoy_data/romfs");
  add_rom_candidate(list, &nc, 16, "./game/romfs");
  add_rom_candidate(list, &nc, 16, "./SuperMeatBoy_data/romfs");
  for(int i=0;i<nc;i++) fprintf(stderr, "creator: extracted romfs at %s\n", list[i]);
  if(nc){ snprintf(out, n, "%s", list[0]); return 1; }
  return 0;
}
static int find_and_load(void){
  char rom[1100];
  if(!find_extracted_romfs(rom, sizeof rom)){ set_status("no extracted game found: press E to extract your dump, or drag a .tp file"); return -1; }
  char p[1300];
  snprintf(p, sizeof p, "%s/gamedata_files/pc/Animations/meatboyanim.tp", rom);
  if(tp_load(p) == 0){ scan_chars(); set_status("found your extracted game: %s", rom); return 0; }
  set_status("found romfs but could not load its textures");
  return -1;
}

/* ---- native file picker (same approach as the runtime's plat_ask_open_file) ---- */
static void shell_quote(char* out, size_t n, const char* in){
#if defined(_WIN32)
  snprintf(out, n, "\"%s\"", in);
#else
  int o = 0;
  if(o < (int)n - 1) out[o++] = '\'';
  for(const char* p = in; *p; p++){
    if(*p == '\''){ if(o + 3 < (int)n){ out[o++]='\''; out[o++]='\\'; out[o++]='\''; out[o++]='\''; } }
    else if(o < (int)n - 1) out[o++] = *p;
  }
  if(o < (int)n - 1) out[o++] = '\'';
  out[o] = 0;
#endif
}
static int ask_open_file(char* out, size_t n, const char* title){
#if defined(__APPLE__)
  static char esc[1024]; int e = 0;
  for(const char* p = title; *p && e < 1000; p++){
    if(*p=='\\' || *p=='"') esc[e++]='\\';
    if(*p=='\n'){ esc[e++]='\\'; esc[e++]='n'; }
    else esc[e++] = *p;
  }
  esc[e] = 0;
  char tmp[] = "/tmp/swr-pick.XXXXXX"; int fd = mkstemp(tmp);
  if(fd < 0) return 0;
  char script[1400];
  snprintf(script, sizeof script, "POSIX path of (choose file with prompt \"%s\")\n", esc);
  (void)!write(fd, script, strlen(script)); close(fd);
  char cmd[300]; snprintf(cmd, sizeof cmd, "osascript %s 2>/dev/null", tmp);
  FILE* p = popen(cmd, "r");
  if(!p){ unlink(tmp); return 0; }
  out[0] = 0;
  if(!fgets(out, (int)n, p)) out[0] = 0;
  pclose(p);
  unlink(tmp);
  out[strcspn(out, "\r\n")] = 0;
  return out[0] != 0;
#elif defined(_WIN32)
  out[0] = 0;
  OPENFILENAMEA of; memset(&of, 0, sizeof of);
  of.lStructSize = sizeof of;
  of.lpstrFilter = "Game dumps (*.nsp;*.xci;*.nup)\0*.nsp;*.xci;*.nup\0Keys (*.keys)\0*.keys\0All files\0*.*\0";
  of.lpstrFile = out; of.nMaxFile = (DWORD)n; of.lpstrTitle = title;
  of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
  return GetOpenFileNameA(&of) && out[0];
#else
  if(!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) return 0;
  char cmd[2048], t[600];
  shell_quote(t, sizeof t, title);
  if(!system("command -v zenity >/dev/null 2>&1"))
    snprintf(cmd, sizeof cmd, "zenity --file-selection --title=%s 2>/dev/null", t);
  else if(!system("command -v kdialog >/dev/null 2>&1"))
    snprintf(cmd, sizeof cmd, "kdialog --title %s --getopenfilename . 2>/dev/null", t);
  else return 0;
  FILE* p = popen(cmd, "r");
  if(!p) return 0;
  out[0] = 0;
  if(!fgets(out, (int)n, p)) out[0] = 0;
  pclose(p);
  out[strcspn(out, "\r\n")] = 0;
  return out[0] != 0;
#endif
}

static int find_setup_py(char* out, size_t n){
  char base[1100] = {0};
  const char* bp = SDL_GetBasePath();
  if(bp) snprintf(base, sizeof base, "%s", bp);
  const char* home = getenv("HOME");
  char cands[6][1200];
  snprintf(cands[0], sizeof cands[0], "%s../Resources/tools/setup.py", base);
  snprintf(cands[1], sizeof cands[1], "%stools/setup.py", base);
  snprintf(cands[2], sizeof cands[2], "./tools/setup.py");
  snprintf(cands[3], sizeof cands[3], "../ReMeat/scripts/setup.py");
  if(home) snprintf(cands[4], sizeof cands[4], "%s/Projects/ReMeat/scripts/setup.py", home);
  snprintf(cands[5], sizeof cands[5], "%s/Projects/SWITCH-RECOMP/scripts/setup.py", home ? home : ".");
  for(int i=0;i<6;i++) if(access(cands[i], 4) == 0){ snprintf(out, n, "%s", cands[i]); return 1; }
  return 0;
}

/* extract the user's dump into the creator's own folder, then load its textures */
static int extract_game(void){
  char dump[1100] = {0}, keys[1100] = {0};
  if(!ask_open_file(dump, sizeof dump, "Pick your Super Meat Boy dump (.nsp, .xci or .nup)")){
    set_status("extraction cancelled");
    return -1;
  }
  size_t dl = strlen(dump);
  int is_nup = dl > 4 && !strcasecmp(dump + dl - 4, ".nup");
  if(!is_nup && !ask_open_file(keys, sizeof keys, "Pick your prod.keys (from your Switch)")){
    set_status("extraction cancelled (prod.keys is required for .nsp/.xci)");
    return -1;
  }
  char setup[1200];
  if(!find_setup_py(setup, sizeof setup)){
    set_status("extractor tools/setup.py not found next to the creator");
    return -1;
  }
  char dest[1100];
  creator_extracted_dir(dest, sizeof dest);
  { char dummy[1300]; snprintf(dummy, sizeof dummy, "%s/.keep", dest); makedirs_for(dummy); }
  /* title.keys auto-detect: next to the dump, else Ryujinx's system folder */
  char tk[1200] = {0};
  snprintf(tk, sizeof tk, "%s", dump);
  { char* s = strrchr(tk, '/'); if(s){ s[1] = 0; strncat(tk, "title.keys", sizeof tk - strlen(tk) - 1); } }
  if(access(tk, 4)) tk[0] = 0;
  if(!tk[0]){
#if defined(__APPLE__)
    const char* home = getenv("HOME");
    if(home) snprintf(tk, sizeof tk, "%s/Library/Application Support/Ryujinx/system/title.keys", home);
#elif defined(_WIN32)
    const char* a = getenv("APPDATA");
    if(a) snprintf(tk, sizeof tk, "%s\\Ryujinx\\system\\title.keys", a);
#else
    const char* home = getenv("HOME");
    if(home) snprintf(tk, sizeof tk, "%s/.config/Ryujinx/system/title.keys", home);
#endif
    if(access(tk, 4)) tk[0] = 0;
  }
  const char* py = "python3";
#if defined(_WIN32)
  py = system("py -3 --version >nul 2>&1") == 0 ? "py -3" : "python";
#else
  if(system("command -v python3 >/dev/null 2>&1")) py = "python";
#endif
  char q1[2400], q2[2400], q3[2400], q4[2400], q5[2400], logp[1300], cmd[8192];
  shell_quote(q1, sizeof q1, setup);
  shell_quote(q2, sizeof q2, dump);
  shell_quote(q3, sizeof q3, keys);
  shell_quote(q4, sizeof q4, dest);
  snprintf(logp, sizeof logp, "%s/extract.log", dest);
  char tkpart[2500] = "";
  if(tk[0]){ shell_quote(q5, sizeof q5, tk); snprintf(tkpart, sizeof tkpart, " --titlekeys=%s", q5); }
  snprintf(cmd, sizeof cmd, "%s %s --game=%s%s%s%s --out-dir=%s > %s 2>&1",
           py, q1, q2, keys[0] ? " --keys=" : "", keys[0] ? q3 : "", tkpart, q4, logp);
  set_status("extracting your dump (about a minute)...");
  draw_text(16, WINH-26, status, C_WHITE, 2);
  SDL_RenderPresent(ren);
  fprintf(stderr, "creator: extracting with: %s\n", cmd);
  int rc = system(cmd);
  char rom[1300];
  snprintf(rom, sizeof rom, "%s/romfs", dest);
  if(rc == 0 && is_extracted_romfs(rom)){
    char p[1500];
    snprintf(p, sizeof p, "%s/gamedata_files/pc/Animations/meatboyanim.tp", rom);
    if(tp_load(p) == 0){
      scan_chars();
      set_status("extracted from your dump — loaded %s", tp_file);
      return 0;
    }
  }
  set_status("extraction failed — details in %s", dest);
  fprintf(stderr, "creator: extraction rc=%d log=%s/extract.log\n", rc, dest);
  return -1;
}

/* ---------------------------------------------------------------- pixel ops */
static inline u8* px_at(int x, int y){
  return (u8*)img->pixels + (size_t)y * img->pitch + (size_t)x * 4;
}
static int colordiff(const u8* a, int r, int g, int b, int al){
  int dr = a[0]-r, dg = a[1]-g, db = a[2]-b, da = a[3]-al;
  return dr*dr + dg*dg + db*db + da*da;
}
static void op_swap(void){
  if(!have_from){ set_status("swap: first pick a source color with the Pick tool (1)"); return; }
  push_undo();
  int t2 = tol*tol*3;
  int n = 0;
  for(int y=0;y<img->h;y++) for(int x=0;x<img->w;x++){
    u8* p = px_at(x,y);
    if(colordiff(p, from_r, from_g, from_b, from_a) <= t2){ p[0]=cur_r; p[1]=cur_g; p[2]=cur_b; n++; }
  }
  dirty_tex = 1;
  set_status("swap: recolored %d px (tol %d)", n, tol);
}
static void flood(int sx, int sy, int mode, int hue_deg){
  /* mode 0 = fill with current color, 1 = hue shift region */
  if(sx<0||sy<0||sx>=img->w||sy>=img->h) return;
  u8* seed = px_at(sx,sy);
  int sr=seed[0], sg=seed[1], sb=seed[2], sa=seed[3];
  u8* seen = calloc((size_t)img->w * img->h, 1);
  int* stack = malloc(sizeof(int) * (size_t)img->w * img->h * 2);
  if(!seen || !stack){ free(seen); free(stack); return; }
  push_undo();
  int sp = 0, n = 0;
  stack[sp++] = sx; stack[sp++] = sy;
  int lim = tol*tol*3;
  if(mode) lim *= 4;
  while(sp){
    int y = stack[--sp], x = stack[--sp];
    if(x<0||y<0||x>=img->w||y>=img->h) continue;
    size_t idx = (size_t)y * img->w + x;
    if(seen[idx]) continue;
    u8* p = px_at(x,y);
    if(colordiff(p, sr, sg, sb, sa) > lim) continue;
    seen[idx] = 1;
    if(mode == 0){ p[0]=cur_r; p[1]=cur_g; p[2]=cur_b; p[3]=cur_a; }
    else {
      /* rgb -> hsv, shift hue, back */
      double r=p[0]/255.0, g=p[1]/255.0, b=p[2]/255.0;
      double mx = r>g? (r>b?r:b) : (g>b?g:b), mn = r<g? (r<b?r:b) : (g<b?g:b), d = mx-mn;
      double hh = 0;
      if(d){ if(mx==r) hh = fmod((g-b)/d, 6); else if(mx==g) hh = (b-r)/d + 2; else hh = (r-g)/d + 4; hh *= 60; if(hh<0) hh += 360; }
      hh += hue_deg; while(hh>=360) hh -= 360; while(hh<0) hh += 360;
      double c = mx, x2 = c * (1 - fabs(fmod(hh/60, 2) - 1)), m = mx - c;
      double rr=0, gg=0, bb=0;
      if(hh<60){ rr=c; gg=x2; } else if(hh<120){ rr=x2; gg=c; } else if(hh<180){ gg=c; bb=x2; }
      else if(hh<240){ gg=x2; bb=c; } else if(hh<300){ rr=x2; bb=c; } else { rr=c; bb=x2; }
      p[0] = (u8)((rr+m)*255); p[1] = (u8)((gg+m)*255); p[2] = (u8)((bb+m)*255);
    }
    n++;
    stack[sp++] = x+1; stack[sp++] = y;
    stack[sp++] = x-1; stack[sp++] = y;
    stack[sp++] = x; stack[sp++] = y+1;
    stack[sp++] = x; stack[sp++] = y-1;
  }
  free(seen); free(stack);
  dirty_tex = 1;
  set_status(mode? "hue shift: %d px (%+d deg)" : "bucket: %d px", n, hue_deg);
}
static void brush_at(int cx, int cy){
  int r = brush;
  for(int y=cy-r;y<=cy+r;y++) for(int x=cx-r;x<=cx+r;x++){
    if(x<0||y<0||x>=img->w||y>=img->h) continue;
    u8* p = px_at(x,y);
    p[0]=cur_r; p[1]=cur_g; p[2]=cur_b; p[3]=cur_a;
  }
}

/* ---------------------------------------------------------------- character list */
static char char_list[256][64];
static int charsel_open;
static int char_count, char_idx;
static void scan_chars(void){
  char_count = 0;
  DIR* d = opendir(tp_dir[0] ? tp_dir : ".");
  if(!d) return;
  struct dirent* e;
  while((e = readdir(d)) && char_count < 256){
    const char* n = e->d_name;
    size_t l = strlen(n);
    if(l > 3 && !strcmp(n + l - 3, ".tp")){
      snprintf(char_list[char_count], 64, "%s", n);
      if(!strcmp(n, tp_file)) char_idx = char_count;
      char_count++;
    }
  }
  closedir(d);
  /* insertion sort by name (qsort needs comparator; simple bubble is fine for <=256) */
  for(int i=0;i<char_count;i++) for(int j=i+1;j<char_count;j++)
    if(strcmp(char_list[j], char_list[i]) < 0){
      char t[64]; memcpy(t, char_list[i], 64); memcpy(char_list[i], char_list[j], 64); memcpy(char_list[j], t, 64);
      if(char_idx == i) char_idx = j; else if(char_idx == j) char_idx = i;
    }
  for(int i=0;i<char_count;i++) if(!strcmp(char_list[i], tp_file)) char_idx = i;
}
static void cycle_char(int dir){
  if(char_count < 2) return;
  char_idx = (char_idx + dir + char_count) % char_count;
  char path[1400];
  snprintf(path, sizeof path, "%s/%s", tp_dir, char_list[char_idx]);
  if(tp_load(path) == 0) set_status("loaded %s (%d/%d)", tp_file, char_idx+1, char_count);
}

/* ---------------------------------------------------------------- view helpers */
static void screen_to_img(int mx, int my, int* ix, int* iy){
  *ix = (int)((mx - g_ox) / g_scale);
  *iy = (int)((my - g_oy) / g_scale);
}
static int sprite_at_point(int mx, int my){
  if(!img || !spr_count) return -1;
  int ix, iy; screen_to_img(mx, my, &ix, &iy);
  int best = -1; long ba = 0;
  for(int i=0;i<spr_count;i++){
    const Sprite* sp = &sprites[i];
    if(sp->w<=0 || sp->h<=0) continue;
    if(ix>=sp->x && ix<sp->x+sp->w && iy>=sp->y && iy<sp->y+sp->h){
      long a = (long)sp->w * sp->h;
      if(best<0 || a<ba){ best=i; ba=a; }
    }
  }
  return best;
}
static int in_viewport(int mx, int my){ return mx>=VP_X && mx<VP_X+VP_W && my>=VP_Y && my<VP_Y+VP_H; }

static const u8 swatches[][3] = {
  {214,48,60},{180,30,40},{240,120,130},{255,200,60},{255,140,40},{120,200,80},{60,180,120},
  {60,160,220},{80,90,240},{160,90,220},{240,230,220},{200,200,200},{128,128,128},{70,70,70},
  {30,30,34},{255,255,255},{0,0,0},{150,90,60},{220,180,140},{90,60,40},{255,170,200},
  {255,80,180},{80,220,220},{30,120,60},{180,220,60},{240,240,120},{255,215,0},{110,60,160}
};
#define NSW (sizeof(swatches)/sizeof(swatches[0]))

static const char* tool_names[] = {"1 Pick", "2 Swap", "3 Bucket", "4 Brush", "5 Hue +"};

#define BTN_Y0 528
#define BTN_H 24
#define BTN_GAP 24
#define BTN_COUNT 9
static const char* btn_labels[BTN_COUNT] = {
  "Swap now (2)", "Undo (U)", "Prev char (F2)", "Next char (F3)",
  "Export (Ctrl+S)", "Install mods (I)", "Find game (G)", "Extract dump (E)",
  "Copy stats...(C)"
};
static char donor_list[64][64];
static int donor_count, donor_idx = -1;
static void donor_dir_path(char* out, size_t n){
  if(romfs_root[0]) snprintf(out, n, "%s/gamedata_files/CharProps", romfs_root);
  else snprintf(out, n, "%s/../../CharProps", tp_dir);
}
/* copy selected fields from a donor character (ability grafting: e.g. Bandage Girl's jump fields) */
static void copy_fields_from(const char* donor, const int* idx, int nidx, const char* what){
  if(!props_data){ set_status("load a character first"); return; }
  char dirp[1300]; donor_dir_path(dirp, sizeof dirp);
  char p[1400];
  snprintf(p, sizeof p, "%s/%s.props", dirp, donor);
  size_t len; u8* d = slurp(p, &len);
  if(!d){ set_status("donor %s not found", donor); return; }
  int dn = (int)((len - 4) / 4);
  int copied = 0;
  for(int k=0;k<nidx;k++){
    int i = idx[k];
    if(i < props_count && i < dn){ float v; memcpy(&v, d + 4 + i*4, 4); props_set(i, v); copied++; }
  }
  free(d);
  if(copied) set_status("%s: copied %d fields from %s — Install to try in game", what, copied, donor);
  else set_status("%s: no fields copied", what);
}
static const int kDoubleJumpFields[] = {3,29,38};   /* Kid+Ogmo share these vs Meat Boy/Bandage Girl: field 3 =300 both, 29/38 nonzero both */
static const int kTimFields[] = {24,26,28,29,30,34,36,38,40,68,69,89};
static void toggle_preset(int tim){
  if(!props_data){ set_status("load a character first"); return; }
  const int* F = tim ? kTimFields : kDoubleJumpFields;
  int nf = tim ? (int)(sizeof(kTimFields)/sizeof(int)) : (int)(sizeof(kDoubleJumpFields)/sizeof(int));
  const char* donor = tim ? "Tim" : "kid";
  const char* what = tim ? "TIM REWIND" : "DOUBLE JUMP";
  u8** bak = tim ? &tim_backup : &dj_backup;
  int* on = tim ? &tim_on : &dj_on;
  banner_col = tim ? (SDL_Color){90,200,240,255} : (SDL_Color){255,170,60,255};
  if(*on){
    if(*bak){ memcpy(props_data, *bak, props_len); free(*bak); *bak = NULL; }
    *on = 0; props_dirty = 1;
    snprintf(banner, sizeof banner, "%s OFF", what);
    banner_until = SDL_GetTicks() + 2500;
    set_status("%s disabled (previous stats restored)", what);
  } else {
    free(*bak); *bak = malloc(props_len); memcpy(*bak, props_data, props_len);
    copy_fields_from(donor, F, nf, what);
    *on = 1;
    snprintf(banner, sizeof banner, "%s ENABLED (from %s)", what, donor);
    banner_until = SDL_GetTicks() + 3500;
  }
}
static void do_copy_stats(void){
  if(!props_data){ set_status("load a character first"); return; }
  char dirp[1300];
  donor_dir_path(dirp, sizeof dirp);
  if(donor_count == 0){
    DIR* d = opendir(dirp);
    if(!d){ set_status("no CharProps folder found for donors"); return; }
    struct dirent* e;
    while((e = readdir(d)) && donor_count < 64){
      const char* nm = e->d_name; size_t l = strlen(nm);
      if(l > 6 && !strcmp(nm + l - 6, ".props")) snprintf(donor_list[donor_count++], 64, "%.*s", (int)l - 6, nm);
    }
    closedir(d);
    for(int i=0;i<donor_count;i++) for(int j=i+1;j<donor_count;j++)
      if(strcmp(donor_list[j], donor_list[i]) < 0){ char t[64]; memcpy(t,donor_list[i],64); memcpy(donor_list[i],donor_list[j],64); memcpy(donor_list[j],t,64); }
    if(!donor_count){ set_status("no donor characters found"); return; }
  }
  donor_idx = (donor_idx + 1) % donor_count;
  char p[1400];
  snprintf(p, sizeof p, "%s/%s.props", dirp, donor_list[donor_idx]);
  size_t len; u8* d = slurp(p, &len);
  if(!d){ set_status("could not read donor %s", donor_list[donor_idx]); return; }
  int dn = (int)((len - 4) / 4);
  int n = props_count < dn ? props_count : dn;
  memcpy(props_data + 4, d + 4, (size_t)n * 4);
  free(d);
  props_dirty = 1;
  set_status("copied stats from %s — tweak fields, then Install (press C again for next donor)", donor_list[donor_idx]);
}
static void do_export(void){
  char pack[1200]; char base[256];
  snprintf(base, sizeof base, "%.*s", (int)strlen(tp_file)-3, tp_file);
  snprintf(pack, sizeof pack, "./MeatBoyCreator-%s", base);
  if(img && export_pack(pack)==0) set_status("exported mod pack: %s (copy into the game's _data/mods/)", pack);
  else set_status("export failed");
}
static void do_button(int i){
  switch(i){
    case 0: g_tool=1; op_swap(); break;
    case 1: do_undo(); break;
    case 2: cycle_char(-1); break;
    case 3: cycle_char(1); break;
    case 4: do_export(); break;
    case 5: install_mod(); break;
    case 6: find_and_load(); break;
    case 7: extract_game(); break;
    case 8: do_copy_stats(); break;
  }
}

int main(int argc, char** argv){
  const char* first = argc > 1 ? argv[1] : NULL;
  if(SDL_Init(SDL_INIT_VIDEO)) { fprintf(stderr, "%s\n", SDL_GetError()); return 1; }
  win = SDL_CreateWindow("Meat Boy Character Creator", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, WINW, WINH, SDL_WINDOW_RESIZABLE);
  ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
  if(!ren) ren = SDL_CreateRenderer(win, -1, 0);
  if(first && tp_load(first) == 0){
    scan_chars();
    set_status("loaded %s — pick a tool on the right, drag & drop .tp files too", tp_file);
  } else if(!img){
    if(find_and_load()) set_status("No extracted game found: press E to extract your dump, or drag a .tp file here");
  }
  if(getenv("CREATOR_VIEW_SPRITES")) view_sprites = 1;
  int running = 1;
  while(running){
    SDL_Event e;
    while(SDL_PollEvent(&e)){
      if(e.type == SDL_QUIT) running = 0;
      else if(e.type == SDL_DROPFILE){
        if(tp_load(e.drop.file) == 0){ scan_chars(); set_status("loaded %s", tp_file); }
        else set_status("could not load that .tp");
        SDL_free(e.drop.file);
      }
      else if(e.type == SDL_MOUSEWHEEL){
        int mx, my; SDL_GetMouseState(&mx, &my);
        if(view_sprites && in_viewport(mx, my)){
          spr_scroll += e.wheel.y < 0 ? 8 : -8;
          if(spr_scroll < 0) spr_scroll = 0;
        }
        else if(props_data && mx < 792 && my >= VP_Y+VP_H){
          props_view0 += e.wheel.y > 0 ? -5 : 5;
          if(props_view0 < 0) props_view0 = 0;
          if(props_view0 > props_count - 10) props_view0 = props_count > 10 ? props_count - 10 : 0;
        }
        else if(in_viewport(mx, my) && img){
          double f = e.wheel.y > 0 ? 1.15 : 1/1.15;
          double nz = g_zoom * f;
          if(nz >= 0.2 && nz <= 12){
            int ix, iy; screen_to_img(mx, my, &ix, &iy);
            g_zoom = nz;
            double fit = VP_W/(double)img->w < VP_H/(double)img->h ? VP_W/(double)img->w : VP_H/(double)img->h;
            g_scale = fit * g_zoom;
            g_ox = mx - ix * g_scale;
            g_oy = my - iy * g_scale;
          }
        }
      }
      else if(e.type == SDL_MOUSEBUTTONDOWN){
        int mx = e.button.x, my = e.button.y;
        if(e.button.button == SDL_BUTTON_RIGHT || e.button.button == SDL_BUTTON_MIDDLE){
          panning = 1; pan_sx = mx; pan_sy = my; pan_ox0 = g_ox; pan_oy0 = g_oy;
        } else if(e.button.button == SDL_BUTTON_LEFT){
          if(charsel_open){
            int col = (mx - 140) / 210, row = (my - 140) / 32;
            int idx = row * 3 + col;
            if(mx >= 140 && my >= 140 && col >= 0 && col < 3 && idx < char_count){
              char path[1400];
              snprintf(path, sizeof path, "%s/%s", tp_dir, char_list[idx]);
              char_idx = idx;
              if(tp_load(path) == 0) set_status("now replacing: %s (atlas + props loaded)", tp_file);
            }
            charsel_open = 0;
          } else if(mx >= 650 && my >= 8 && my < 44 && tp_file[0]){
            charsel_open = 1;   /* click the character name to choose who to replace */
          } else {
          mouse_down = 1;
          if(my>=VP_Y+6 && my<VP_Y+26 && mx>=VP_X+6 && mx<VP_X+70){ view_sprites=0; }
          else if(my>=VP_Y+6 && my<VP_Y+26 && mx>=VP_X+76 && mx<VP_X+152){ view_sprites=1; }
          else if(!view_sprites && my>=VP_Y+6 && my<VP_Y+26 && mx>=VP_X+158 && mx<VP_X+250){ show_outlines=!show_outlines; }
          else if(img && view_sprites && in_viewport(mx,my)){
            int cols=8, cellW=VP_W/cols, cellH=78;
            int col=(mx-VP_X)/cellW, row=(my-VP_Y)/cellH;
            int want = spr_scroll + row*cols + col;
            int seen=-1;
            for(int si=0;si<spr_count;si++){
              if(sprites[si].w<=0 || sprites[si].h<=0) continue;
              if(++seen==want){ spr_sel=si; break; }
            }
            if(spr_sel>=0 && seen==want){
              const Sprite* sp=&sprites[spr_sel];
              double fit = VP_W/(double)img->w < VP_H/(double)img->h ? VP_W/(double)img->w : VP_H/(double)img->h;
              double ns = (VP_W*0.6/sp->w < VP_H*0.6/sp->h) ? VP_W*0.6/sp->w : VP_H*0.6/sp->h;
              if(ns<fit*0.5) ns=fit*0.5; if(ns>fit*16) ns=fit*16;
              g_scale=ns; g_zoom=ns/fit;
              g_ox = VP_X + (VP_W - sp->w*g_scale)/2 - sp->x*g_scale;
              g_oy = VP_Y + (VP_H - sp->h*g_scale)/2 - sp->y*g_scale;
              view_sprites=0;
              set_status("sprite #%d (%dx%d @%d,%d) — paint tools apply here", sp->idx, sp->w, sp->h, sp->x, sp->y);
            }
          }
          else if(img && in_viewport(mx, my)){
            int ix, iy; screen_to_img(mx, my, &ix, &iy);
            { int hs=sprite_at_point(mx,my); if(hs>=0) spr_sel=hs; }
            if(ix>=0 && iy>=0 && ix<img->w && iy<img->h){
              u8* p = px_at(ix, iy);
              if(g_tool == 0){ from_r=p[0]; from_g=p[1]; from_b=p[2]; from_a=p[3]; have_from=1; set_status("picked #%02x%02x%02x (swap source)", p[0],p[1],p[2]); }
              else if(g_tool == 1){ cur_r=p[0]; cur_g=p[1]; cur_b=p[2]; cur_a=p[3]; set_status("current color #%02x%02x%02x — now press Swap (or click the Swap tool)", p[0],p[1],p[2]); }
              else if(g_tool == 2){ flood(ix, iy, 0, 0); }
              else if(g_tool == 3){ push_undo(); brush_at(ix, iy); dirty_tex=1; }
              else if(g_tool == 4){ flood(ix, iy, 1, (e.button.state & KMOD_SHIFT) ? -15 : 15); }
            }
          }
          /* props rows (below the atlas) */
          if(props_data && my >= VP_Y+VP_H+2 && my < VP_Y+VP_H+22){
            if(mx >= VP_X+500 && mx < VP_X+650) toggle_preset(0);
            else if(mx >= VP_X+660 && mx < VP_X+790) toggle_preset(1);
          }
          if(props_data && mx < 792 && my >= VP_Y+VP_H+24 && my < VP_Y+VP_H+24+10*16){
            int row = props_view0 + (my - (VP_Y+VP_H+24)) / 16;
            if(row < props_count){
              if(mx >= VP_X+430 && mx < VP_X+460){ props_set(row, props_get(row)*0.9f); props_sel=row; set_status("field %d = %.5g", row, props_get(row)); }
              else if(mx >= VP_X+470 && mx < VP_X+500){ props_set(row, props_get(row)*1.1f); props_sel=row; set_status("field %d = %.5g", row, props_get(row)); }
              else props_sel = row;
            }
          }
          /* panel clicks: tools, swatches, buttons */
          if(mx >= 800){
            for(int t=0;t<5;t++){
              int ty = 120 + t*34;
              if(my>=ty && my<ty+30){ g_tool=t; set_status("tool: %s", tool_names[t]); }
            }
            /* swatches: grid starts x=810,y=310, cell 34x26 */
            if(my>=310 && mx>=810){
              int col = (mx-810)/36, row = (my-310)/28;
              int idx = row*7 + col;
              if(col<7 && idx < (int)NSW){ cur_r=swatches[idx][0]; cur_g=swatches[idx][1]; cur_b=swatches[idx][2]; cur_a=255; set_status("color #%02x%02x%02x", cur_r,cur_g,cur_b); }
            }
            for(int bi=0; bi<BTN_COUNT; bi++){
              int by = BTN_Y0 + bi*BTN_GAP;
              if(my>=by && my<by+BTN_H && mx>=810 && mx<1130){ do_button(bi); break; }
            }
          }
          }   /* end else (not charsel popup / name click) */
        }
      }
      else if(e.type == SDL_MOUSEBUTTONUP){
        mouse_down = 0; panning = 0;
      }
      else if(e.type == SDL_MOUSEMOTION){
        if(panning){ g_ox = pan_ox0 + (e.motion.x - pan_sx); g_oy = pan_oy0 + (e.motion.y - pan_sy); }
        else if(mouse_down && g_tool == 3 && img){
          int ix, iy; screen_to_img(e.motion.x, e.motion.y, &ix, &iy);
          brush_at(ix, iy); dirty_tex = 1;
        }
      }
      else if(e.type == SDL_KEYDOWN){
        switch(e.key.keysym.sym){
          case SDLK_1: g_tool=0; set_status("tool: Pick (click a pixel to set the swap source)"); break;
          case SDLK_2: g_tool=1; set_status("tool: Swap (click pixels to recolor everything matching the picked source)"); break;
          case SDLK_3: g_tool=2; set_status("tool: Bucket (click to flood-fill with the current color)"); break;
          case SDLK_4: g_tool=3; set_status("tool: Brush (drag to paint)"); break;
          case SDLK_5: g_tool=4; set_status("tool: Hue (click region for +15 deg, Shift+click -15)"); break;
          case SDLK_LEFTBRACKET: if(tol>0) tol--; set_status("tolerance %d", tol); break;
          case SDLK_RIGHTBRACKET: if(tol<250) tol++; set_status("tolerance %d", tol); break;
          case SDLK_COMMA: if(brush>1) brush--; set_status("brush %d", brush); break;
          case SDLK_PERIOD: if(brush<24) brush++; set_status("brush %d", brush); break;
          case SDLK_TAB: comp_sel=(comp_sel+1)%3; set_status("adjusting %c (Shift+Up/Down)", "RGB"[comp_sel]); break;
          case SDLK_LEFT: if(props_data){ props_set(props_sel, props_get(props_sel)*0.9f); set_status("field %d = %.5g", props_sel, props_get(props_sel)); } break;
          case SDLK_RIGHT: if(props_data){ props_set(props_sel, props_get(props_sel)*1.1f); set_status("field %d = %.5g", props_sel, props_get(props_sel)); } break;
          case SDLK_UP: if(e.key.keysym.mod & KMOD_SHIFT){ u8* c = comp_sel==0?&cur_r:comp_sel==1?&cur_g:&cur_b; *c = *c<247? *c+8:255; set_status("color #%02x%02x%02x",cur_r,cur_g,cur_b); } break;
          case SDLK_DOWN: if(e.key.keysym.mod & KMOD_SHIFT){ u8* c = comp_sel==0?&cur_r:comp_sel==1?&cur_g:&cur_b; *c = *c>7? *c-8:0; set_status("color #%02x%02x%02x",cur_r,cur_g,cur_b); } break;
          case SDLK_PAGEUP:
            if(view_sprites){ spr_scroll = spr_scroll > 48 ? spr_scroll - 48 : 0; }
            else props_view0 = props_view0 > 10 ? props_view0 - 10 : 0;
            break;
          case SDLK_PAGEDOWN:
            if(view_sprites){ spr_scroll += 48; if(spr_scroll > spr_count) spr_scroll = spr_count; }
            else { props_view0 += 10; if(props_view0 > props_count - 10) props_view0 = props_count > 10 ? props_count - 10 : 0; }
            break;
          case SDLK_v: view_sprites = !view_sprites; set_status(view_sprites? "sprites view: click a frame to edit it in the atlas (V toggles)" : "atlas view"); break;
          case SDLK_o: show_outlines = !show_outlines; break;
          case SDLK_c: do_copy_stats(); break;
          case SDLK_F2: cycle_char(-1); break;
          case SDLK_F3: cycle_char(1); break;
          case SDLK_u:
            if(e.key.keysym.mod & KMOD_CTRL) do_undo();
            break;
          case SDLK_z:
            if(e.key.keysym.mod & KMOD_CTRL) do_undo();
            break;
          case SDLK_s:
            if(e.key.keysym.mod & KMOD_CTRL){
              char pack[1200]; char base[256];
              snprintf(base, sizeof base, "%.*s", (int)strlen(tp_file)-3, tp_file);
              snprintf(pack, sizeof pack, "./MeatBoyCreator-%s", base);
              if(img && export_pack(pack)==0) set_status("exported mod pack: %s", pack);
            }
            break;
          case SDLK_i:
            install_mod();
            break;
          case SDLK_g:
            find_and_load();
            break;
          case SDLK_e:
            extract_game();
            break;
          case SDLK_ESCAPE: if(charsel_open){ charsel_open = 0; break; } running = 0; break;
        }
      }
    }

    /* ---- draw ---- */
    SDL_SetRenderDrawColor(ren, 18, 21, 28, 255);
    SDL_RenderClear(ren);
    /* checkerboard behind atlas */
    for(int y=0;y<VP_H;y+=24) for(int x=0;x<VP_W;x+=24){
      if(((x/24)+(y/24))&1) continue;
      SDL_SetRenderDrawColor(ren, 52, 58, 70, 255);
      SDL_Rect rc = { VP_X+x, VP_Y+y, 24, 24 };
      SDL_RenderFillRect(ren, &rc);
    }
    frame_rect(VP_X, VP_Y, VP_W, VP_H, C_DIM);
    if(img){
      if(dirty_tex){
        SDL_UpdateTexture(tex, NULL, img->pixels, img->pitch);
        dirty_tex = 0;
      }
      SDL_Rect vp = { VP_X, VP_Y, VP_W, VP_H };
      if(view_sprites){
        /* sprite browser: every .itx frame as a labeled thumbnail, in file order */
        SDL_RenderSetClipRect(ren, &vp);
        if(spr_count == 0){
          draw_text(VP_X+20, VP_Y+20, "No sprite coords found for this character\n(no <name>_coords.itx next to the atlas)", C_DIM, 2);
        } else {
          int cols = 8, cellW = VP_W/cols, cellH = 78;
          int seen = 0;
          for(int si=0; si<spr_count; si++){
            const Sprite* sp = &sprites[si];
            if(sp->w<=0 || sp->h<=0) continue;
            if(seen < spr_scroll){ seen++; continue; }
            int pos = seen - spr_scroll;
            int col = pos%cols, row = pos/cols;
            if(row*cellH >= VP_H) break;
            int cx = VP_X+col*cellW, cy = VP_Y+row*cellH;
            SDL_Rect cell = {cx+2, cy+2, cellW-4, cellH-4};
            SDL_SetRenderDrawColor(ren, si==spr_sel?64:36, si==spr_sel?84:44, si==spr_sel?104:60, 255);
            SDL_RenderFillRect(ren, &cell);
            int rot90 = fabsf(sp->rot) > 0.1f;
            int sw = rot90? sp->h : sp->w, sh = rot90? sp->w : sp->h;
            double sc = (cellW-12)/(double)sw < (cellH-24)/(double)sh ? (cellW-12)/(double)sw : (cellH-24)/(double)sh;
            if(sc < 0.01) sc = 0.01;
            SDL_Rect src = {sp->x, sp->y, sp->w, sp->h};
            SDL_Rect dst = {cx+(cellW-(int)(sw*sc))/2, cy+3+(cellH-24-(int)(sh*sc))/2, (int)(sw*sc), (int)(sh*sc)};
            if(rot90) SDL_RenderCopyEx(ren, tex, &src, &dst, -sp->rot*180.0f/3.14159265f, NULL, SDL_FLIP_NONE);
            else SDL_RenderCopy(ren, tex, &src, &dst);
            char ib[48]; snprintf(ib, sizeof ib, "#%d %dx%d", sp->idx, sw, sh);
            draw_text(cx+5, cy+cellH-18, ib, si==spr_sel? C_ACC : C_DIM, 1);
            seen++;
          }
        }
        SDL_RenderSetClipRect(ren, NULL);
      } else {
        int dw = (int)(img->w * g_scale), dh = (int)(img->h * g_scale);
        SDL_Rect dst = { (int)g_ox, (int)g_oy, dw, dh };
        SDL_RenderSetClipRect(ren, &vp);
        SDL_RenderCopy(ren, tex, NULL, &dst);
        if(show_outlines && spr_count){
          SDL_SetRenderDrawColor(ren, 100,125,165,255);
          for(int si=0;si<spr_count;si++){
            const Sprite* sp=&sprites[si];
            if(sp->w<=0||sp->h<=0) continue;
            SDL_Rect r={(int)(g_ox+sp->x*g_scale),(int)(g_oy+sp->y*g_scale),(int)(sp->w*g_scale),(int)(sp->h*g_scale)};
            SDL_RenderDrawRect(ren,&r);
          }
        }
        SDL_RenderSetClipRect(ren, NULL);
        int mx0, my0; SDL_GetMouseState(&mx0, &my0);
        int hov = sprite_at_point(mx0, my0);
        if(hov>=0){
          const Sprite* sp=&sprites[hov];
          SDL_SetRenderDrawColor(ren,235,235,235,255);
          SDL_Rect r={(int)(g_ox+sp->x*g_scale),(int)(g_oy+sp->y*g_scale),(int)(sp->w*g_scale),(int)(sp->h*g_scale)};
          SDL_RenderDrawRect(ren,&r);
        }
        if(spr_sel>=0 && spr_sel<spr_count){
          const Sprite* sp=&sprites[spr_sel];
          SDL_SetRenderDrawColor(ren,255,170,60,255);
          for(int o=0;o<2;o++){
            SDL_Rect r={(int)(g_ox+sp->x*g_scale)-o,(int)(g_oy+sp->y*g_scale)-o,(int)(sp->w*g_scale)+2*o,(int)(sp->h*g_scale)+2*o};
            SDL_RenderDrawRect(ren,&r);
          }
          if(sp->w*g_scale>=40){
            char ib[64]; snprintf(ib,sizeof ib,"#%d %dx%d @%d,%d",sp->idx,sp->w,sp->h,sp->x,sp->y);
            draw_text((int)(g_ox+sp->x*g_scale)+3,(int)(g_oy+sp->y*g_scale)+3, ib, C_ACC, 1);
          }
        }
      }
      /* view toggles (over the atlas corner) */
      rect(VP_X+6, VP_Y+6, 64, 20, !view_sprites? (SDL_Color){48,60,80,255} : (SDL_Color){30,36,48,255});
      draw_text(VP_X+10, VP_Y+11, "[Atlas]", C_WHITE, 1);
      rect(VP_X+76, VP_Y+6, 76, 20, view_sprites? (SDL_Color){48,60,80,255} : (SDL_Color){30,36,48,255});
      draw_text(VP_X+80, VP_Y+11, "[Sprites]", C_WHITE, 1);
      if(!view_sprites){
        rect(VP_X+158, VP_Y+6, 92, 20, show_outlines? (SDL_Color){48,60,80,255} : (SDL_Color){30,36,48,255});
        draw_text(VP_X+162, VP_Y+11, "[Outlines]", C_WHITE, 1);
      }
    } else {
      draw_text(VP_X+20, VP_Y+20, "Drop a .tp texture file here\n(or launch with one as the argument)", C_DIM, 2);
    }
    /* character props panel (below the atlas) */
    if(props_data){
      char ph[160];
      snprintf(ph, sizeof ph, "Props fields %d-%d of %d (scroll: wheel/PgUp/PgDn):", props_view0+1, props_view0+10<props_count?props_view0+10:props_count, props_count);
      draw_text(VP_X, VP_Y+VP_H+8, ph, C_WHITE, 1);
      rect(VP_X+500, VP_Y+VP_H+2, 150, 18, dj_on? (SDL_Color){214,110,40,255} : (SDL_Color){44,54,72,255});
      frame_rect(VP_X+500, VP_Y+VP_H+2, 150, 18, dj_on? C_WHITE : C_DIM);
      draw_text(VP_X+506, VP_Y+VP_H+7, dj_on? "ON: Double jump (Kid)" : "Double jump (Kid)", dj_on? (SDL_Color){20,20,20,255} : C_WHITE, 1);
      rect(VP_X+660, VP_Y+VP_H+2, 130, 18, tim_on? (SDL_Color){50,170,220,255} : (SDL_Color){44,54,72,255});
      frame_rect(VP_X+660, VP_Y+VP_H+2, 130, 18, tim_on? C_WHITE : C_DIM);
      draw_text(VP_X+666, VP_Y+VP_H+7, tim_on? "ON: Tim rewind" : "Tim rewind", tim_on? (SDL_Color){10,30,40,255} : C_WHITE, 1);
      for(int r=0;r<10 && props_view0+r<props_count;r++){
        int i = props_view0 + r;
        int ry = VP_Y+VP_H+24 + r*16;
        if(i==props_sel) rect(VP_X, ry-2, 760, 16, (SDL_Color){48,60,80,255});
        if(dj_on && field_in_set(i, kDoubleJumpFields, (int)(sizeof(kDoubleJumpFields)/sizeof(int)))) rect(VP_X, ry, 4, 14, (SDL_Color){255,170,60,255});
        else if(tim_on && field_in_set(i, kTimFields, (int)(sizeof(kTimFields)/sizeof(int)))) rect(VP_X, ry, 4, 14, (SDL_Color){90,200,240,255});
        char lab[48];
        if(i<11) snprintf(lab, sizeof lab, "%s", field_names[i]);
        else if(i>=12 && i<=41) snprintf(lab, sizeof lab, "State slot %d%c", (i-12)/2, i%2? 'B':'A');
        else snprintf(lab, sizeof lab, "Field %d", i);
        draw_text(VP_X+4, ry, lab, C_WHITE, 2);
        char vb[48];
        snprintf(vb, sizeof vb, "%.5g", props_get(i));
        draw_text(VP_X+300, ry, vb, C_ACC, 2);
        rect(VP_X+430, ry-2, 30, 16, (SDL_Color){44,54,72,255});
        draw_text(VP_X+440, ry, "-", C_WHITE, 2);
        rect(VP_X+470, ry-2, 30, 16, (SDL_Color){44,54,72,255});
        draw_text(VP_X+480, ry, "+", C_WHITE, 2);
      }
    } else {
      draw_text(VP_X, VP_Y+VP_H+8, "(no .props file found for this character)", C_DIM, 2);
    }
    draw_text(VP_X, 14, "Meat Boy Character Creator", C_WHITE, 3);
    if(tp_file[0]){
      char who[300];
      snprintf(who, sizeof who, "%s (%d/%d)", tp_file, char_count? char_idx+1:0, char_count);
      draw_text(656, 22, who, C_ACC, 2);
    }
    /* right panel */
    rect(792, VP_Y, WINW-792-8, VP_H, C_PANEL);
    draw_text(810, VP_Y+10, "Tools", C_WHITE, 2);
    static const char* tool_help[] = {
      "Pick: click pixel = swap source",
      "Swap: click pixel = recolor all matching",
      "Bucket: flood fill region",
      "Brush: drag to paint",
      "Hue: click region +15deg (Shift: -15)"
    };
    for(int t=0;t<5;t++){
      int ty = 120 + t*34;
      if(g_tool==t) rect(804, ty-2, 300, 28, (SDL_Color){48,60,80,255});
      draw_text(810, ty, tool_names[t], C_WHITE, 2);
      draw_text(810, ty+32, "", C_DIM, 1);
      (void)tool_help;
    }
    draw_text(810, 300, "Colors (click / Tab+Shift+Up/Down)", C_WHITE, 1);
    /* current color box */
    rect(810, 322, 34, 26, (SDL_Color){cur_r,cur_g,cur_b,255});
    frame_rect(810, 322, 34, 26, C_WHITE);
    char hex[16]; snprintf(hex, sizeof hex, "#%02x%02x%02x", cur_r, cur_g, cur_b);
    draw_text(852, 330, hex, C_WHITE, 2);
    if(have_from){
      rect(810, 352, 34, 26, (SDL_Color){from_r,from_g,from_b,from_a});
      frame_rect(810, 352, 34, 26, C_DIM);
      char hx2[16]; snprintf(hx2, sizeof hx2, "from #%02x%02x%02x", from_r, from_g, from_b);
      draw_text(852, 360, hx2, C_DIM, 2);
    }
    for(int i=0;i<(int)NSW;i++){
      int col = i%7, row = i/7;
      int cx = 810 + col*36, cy = 386 + row*28;
      rect(cx, cy, 32, 24, (SDL_Color){swatches[i][0],swatches[i][1],swatches[i][2],255});
      frame_rect(cx, cy, 32, 24, C_DIM);
    }
    draw_text(810, 498, "tolerance [ ]  brush , .", C_WHITE, 1);
    char nums[64];
    snprintf(nums, sizeof nums, "tol %d   brush %d", tol, brush);
    draw_text(810, 516, nums, C_ACC, 2);
    /* buttons */
    for(int bi=0; bi<BTN_COUNT; bi++){
      int by = BTN_Y0 + bi*BTN_GAP;
      rect(810, by, 320, BTN_H, (SDL_Color){44,54,72,255});
      frame_rect(810, by, 320, BTN_H, C_DIM);
      draw_text(820, by+4, btn_labels[bi], C_WHITE, 2);
    }
    /* mouse hover readout */
    int mx, my; SDL_GetMouseState(&mx, &my);
    if(img && in_viewport(mx, my)){
      int ix, iy; screen_to_img(mx, my, &ix, &iy);
      if(ix>=0 && iy>=0 && ix<img->w && iy<img->h){
        u8* p = px_at(ix, iy);
        char b2[128];
        int hov = sprite_at_point(mx,my);
        if(hov>=0){ const Sprite* sp=&sprites[hov]; snprintf(b2, sizeof b2, "px %d,%d #%02x%02x%02x a=%d  sprite #%d %dx%d @%d,%d", ix, iy, p[0],p[1],p[2],p[3], sp->idx, sp->w, sp->h, sp->x, sp->y); }
        else snprintf(b2, sizeof b2, "px %d,%d  #%02x%02x%02x a=%d", ix, iy, p[0],p[1],p[2], p[3]);
        draw_text(VP_X+4, VP_Y+VP_H-24, b2, C_ACC, 2);
      }
    }
    draw_text(16, WINH-26, status, C_WHITE, 2);
    if(charsel_open){
      /* character chooser popup: pick who to replace */
      SDL_SetRenderDrawColor(ren, 12, 14, 20, 255);
      SDL_Rect bg = { 120, 110, 940, 560 };
      SDL_RenderFillRect(ren, &bg);
      frame_rect(120, 110, 940, 560, C_WHITE);
      draw_text(140, 122, "Choose a character to replace (its atlas + props load for editing)", C_WHITE, 2);
      for(int i=0;i<char_count;i++){
        int cx = 140 + (i%3)*210, cy = 156 + (i/3)*34;
        if(i == char_idx) rect(cx-4, cy-3, 200, 26, (SDL_Color){48,60,80,255});
        draw_text(cx, cy, char_list[i], i==char_idx? C_ACC : C_WHITE, 2);
      }
    }
    if(SDL_GetTicks() < banner_until){
      int tw = (int)strlen(banner)*24;
      SDL_Rect br = {(WINW-tw)/2-12, VP_Y+34, tw+24, 42};
      SDL_SetRenderDrawColor(ren, 14,16,22,255);
      SDL_RenderFillRect(ren, &br);
      frame_rect(br.x, br.y, br.w, br.h, banner_col);
      draw_text(br.x+12, br.y+11, banner, banner_col, 3);
    }
    SDL_RenderPresent(ren);
    { static int shot_done; static int shot_frames;   /* CREATOR_SHOT=1: dump the framebuffer PPM once (UI verification) */
      if(!shot_done && getenv("CREATOR_SHOT") && ++shot_frames > 15){
        shot_done = 1;
        int ow, oh; SDL_GetRendererOutputSize(ren, &ow, &oh);
        u8* buf = malloc((size_t)ow * oh * 4);
        if(buf && SDL_RenderReadPixels(ren, NULL, SDL_PIXELFORMAT_RGBA8888, buf, ow*4) == 0){
          FILE* f = fopen("/tmp/creator-shot.ppm", "wb");
          if(f){
            fprintf(f, "P6\n%d %d\n255\n", ow, oh);
            for(int i=0;i<ow*oh;i++){ u8 rgb[3] = { buf[(size_t)i*4+3], buf[(size_t)i*4+2], buf[(size_t)i*4+1] }; fwrite(rgb, 1, 3, f); }   /* readback is ABGR-memory order */
            fclose(f);
            fprintf(stderr, "creator: wrote /tmp/creator-shot.ppm (%dx%d)\n", ow, oh);
          }
        }
        free(buf);
      } }
    SDL_Delay(8);
  }
  return 0;
}
