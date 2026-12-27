/* Jellyfin Trickplay seek previews (see trickplay.h). */
#include "core/trickplay.h"
#include "core/jellyfin.h"
#include "core/prevspike.h"
#include "core/stremio.h"
#include "core/net.h"
#include "core/json.h"
#include "ui/img.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct {
  int ready;
  unsigned tok;
  unsigned req;
  char vid[SB_VID];
  char wantMsId[128];
  char msId[128];
  double startSec;
  int width;
  int height;
  int tileW;
  int tileH;
  int count;
  double intervalMs;
} T;

static void tp_tile_dims(int *reqW, int *reqH) {
  int w = T.tileW * T.width;
  int h = T.tileH * T.height;
  int maxDim = w > h ? w : h;
  if (maxDim > 1600 && maxDim > 0) {
    w = w * 1600 / maxDim;
    h = h * 1600 / maxDim;
  }
  *reqW = w;
  *reqH = h;
}

static int tp_tile_url(int tileIdx, char *url, size_t cap) {
  if (!T.ready || tileIdx < 0 || T.tileW <= 0 || T.tileH <= 0 || T.count <= 0) return 0;
  int perTile = T.tileW * T.tileH;
  if (perTile <= 0) return 0;
  int totalTiles = (T.count + perTile - 1) / perTile;
  if (tileIdx >= totalTiles) return 0;
  const char *srv = jf_server_url();
  const char *tok = sb_auth_key();
  if (!srv[0] || !tok || !*tok) return 0;
  snprintf(url, cap, "%s/Videos/%s/Trickplay/%d/%d.jpg?MediaSourceId=%s&api_key=%s",
           srv, T.vid, T.width, tileIdx, T.msId, tok);
  return 1;
}

static void tp_prefetch_tile(int tileIdx) {
  char url[768];
  if (!tp_tile_url(tileIdx, url, sizeof url)) return;
  if (!img_loaded(url) && !img_failed(url)) {
    int reqW = 0, reqH = 0;
    tp_tile_dims(&reqW, &reqH);
    img_prefetch(url, reqW, reqH);
  }
}

static void on_tp_meta(int st, const unsigned char *b, size_t n, void *ud) {
  (void)n;
  unsigned tok = (unsigned)(uintptr_t)ud;
  if (tok != T.tok) return;
  T.req = 0;
  if (st < 200 || st >= 300 || !b) return;

  cJSON *j = net_json(b);
  const cJSON *tp = js_obj(j, "Trickplay");
  if (!tp) { net_json_free(j); return; }

  const cJSON *msObj = T.wantMsId[0] ? cJSON_GetObjectItemCaseSensitive(tp, T.wantMsId) : NULL;
  if (!cJSON_IsObject(msObj)) msObj = tp->child;
  if (!cJSON_IsObject(msObj) || !msObj->string || !msObj->string[0]) {
    net_json_free(j);
    return;
  }

  /* Pick the resolution closest to ~320px width with valid tile metadata */
  const cJSON *best = NULL, *wObj;
  int bestScore = 1 << 30;
  cJSON_ArrayForEach(wObj, msObj) {
    if (!cJSON_IsObject(wObj)) continue;
    int w = (int)js_num(wObj, "Width", 0);
    int h = (int)js_num(wObj, "Height", 0);
    int tw = (int)js_num(wObj, "TileWidth", 0);
    int th = (int)js_num(wObj, "TileHeight", 0);
    int cnt = (int)js_num(wObj, "ThumbnailCount", 0);
    double iv = js_num(wObj, "Interval", 0);
    if (w <= 0 || h <= 0 || tw <= 0 || th <= 0 || cnt <= 0 || iv <= 0) continue;
    int score = w >= 320 ? (w - 320) : (320 - w) * 2;
    if (!best || score < bestScore) {
      best = wObj;
      bestScore = score;
    }
  }

  if (best) {
    snprintf(T.msId, sizeof T.msId, "%s", msObj->string);
    T.width = (int)js_num(best, "Width", 0);
    T.height = (int)js_num(best, "Height", 0);
    T.tileW = (int)js_num(best, "TileWidth", 0);
    T.tileH = (int)js_num(best, "TileHeight", 0);
    T.count = (int)js_num(best, "ThumbnailCount", 0);
    T.intervalMs = js_num(best, "Interval", 0);
    T.ready = 1;
    fprintf(stderr, "[trickplay] ready for %s: %dx%d (%dx%d tiles, %d thumbs, %.0f ms)\n",
            T.vid, T.width, T.height, T.tileW, T.tileH, T.count, T.intervalMs);
    if (prev_enabled()) tp_prefetch(T.startSec);
  }
  net_json_free(j);
}

void tp_close(void) {
  if (T.req) net_cancel(T.req);
  unsigned nextTok = T.tok + 1;
  memset(&T, 0, sizeof T);
  T.tok = nextTok ? nextTok : 1;
}

void tp_open(const char *vid, const char *msId, double startSec) {
  tp_close();
  const char *srv = jf_server_url();
  const char *uid = sb_user_id();
  if (!srv[0] || !uid[0] || !sb_auth_key() || !vid || !*vid) return;

  snprintf(T.vid, sizeof T.vid, "%s", vid);
  snprintf(T.wantMsId, sizeof T.wantMsId, "%s", msId ? msId : "");
  T.startSec = startSec > 0 ? startSec : 0;
  char url[640], hdr[512];
  snprintf(url, sizeof url, "%s/Users/%s/Items/%s?Fields=Trickplay", srv, uid, vid);
  jf_auth_header(hdr, sizeof hdr);
  T.req = net_get_hdr(url, hdr, on_tp_meta, (void *)(uintptr_t)T.tok);
}

void tp_prefetch(double tSec) {
  if (!T.ready || T.intervalMs <= 0 || T.tileW <= 0 || T.tileH <= 0 || T.count <= 0) return;
  if (tSec < 0) tSec = 0;

  int idx = (int)(tSec * 1000.0 / T.intervalMs);
  if (idx < 0) idx = 0;
  if (idx >= T.count) idx = T.count - 1;

  int perTile = T.tileW * T.tileH;
  if (perTile <= 0) return;
  int tileIdx = idx / perTile;
  int local = idx % perTile;

  tp_prefetch_tile(tileIdx);
  if ((perTile - local) * (T.intervalMs / 1000.0) <= 60.0) {
    tp_prefetch_tile(tileIdx + 1);
  }
}

int tp_available(void) {
  return T.ready;
}

double tp_slot(void) {
  return T.ready && T.intervalMs > 0 ? T.intervalMs / 1000.0 : 10.0;
}

int tp_get(double tSec, SpPic *out) {
  if (!T.ready || !out || tSec < 0 || T.intervalMs <= 0 || T.tileW <= 0 || T.tileH <= 0 || T.count <= 0) return 0;

  int idx = (int)(tSec * 1000.0 / T.intervalMs);
  if (idx < 0) idx = 0;
  if (idx >= T.count) idx = T.count - 1;

  int perTile = T.tileW * T.tileH;
  if (perTile <= 0) return 0;
  int tileIdx = idx / perTile;
  int local = idx % perTile;
  int col = local % T.tileW;
  int row = local / T.tileW;

  char url[768];
  if (!tp_tile_url(tileIdx, url, sizeof url)) return 0;

  int reqW = 0, reqH = 0;
  tp_tile_dims(&reqW, &reqH);

  GLuint tex = img_get(url, reqW, reqH, NULL);
  if (!tex) {
    img_urgent(url, reqW, reqH);
    return 0;
  }

  if (local >= perTile - 3) tp_prefetch_tile(tileIdx + 1);
  if (local < 3 && tileIdx > 0) tp_prefetch_tile(tileIdx - 1);

  float u0 = (float)col / (float)T.tileW;
  float u1 = (float)(col + 1) / (float)T.tileW;
  float v0 = (float)row / (float)T.tileH;
  float v1 = (float)(row + 1) / (float)T.tileH;
  float du = reqW > 0 ? 0.5f / (float)reqW : 0.0f;
  float dv = reqH > 0 ? 0.5f / (float)reqH : 0.0f;
  if (u1 - u0 > 2.0f * du) { u0 += du; u1 -= du; }
  if (v1 - v0 > 2.0f * dv) { v0 += dv; v1 -= dv; }

  memset(out, 0, sizeof *out);
  out->tex = tex;
  out->w = T.width;
  out->h = T.height;
  out->exact = 1;
  out->t = idx * (T.intervalMs / 1000.0);
  out->u0 = u0;
  out->u1 = u1;
  out->v0 = v0;
  out->v1 = v1;
  out->k = idx;
  return 1;
}
