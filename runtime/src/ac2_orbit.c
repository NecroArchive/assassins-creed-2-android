/*
 * ac2_orbit.c - Offline implementation of Ubisoft Orbit R2 (ubiorbitapi_r2.dll)
 * for Assassin's Creed II. All 22 MgOrbitdll* exports are __cdecl.
 *
 * Async requests are queued and completed on MgOrbitdllUpdate() by invoking
 * the game's C++ listener vtable[0] (__thiscall, ecx = listener).
 * Savegames persist as real files under <user_dir>/Saves/<productId>/<saveId>.sav
 * (with optional .name UTF-16LE metadata sidecar).
 */
#define _GNU_SOURCE
#include "tmrt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

extern char g_user_dir[];   /* k32_file.c */

/* ------------------------------------------------ queued async callbacks */
typedef struct {
    int used;
    uint32_t listener;   /* guest C++ listener object (ecx = listener, call [[listener]+0]) */
    int nargs;
    uint32_t args[5];
} orbit_cb;

#define MAX_CBS 128
static orbit_cb g_cbs[MAX_CBS];
static uint32_t g_next_req_id = 1;

static void queue_cb(uint32_t listener, int nargs, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4) {
    if (!listener) return;
    for (int i = 0; i < MAX_CBS; i++) {
        if (!g_cbs[i].used) {
            g_cbs[i].used = 1;
            g_cbs[i].listener = listener;
            g_cbs[i].nargs = nargs;
            g_cbs[i].args[0] = a0; g_cbs[i].args[1] = a1; g_cbs[i].args[2] = a2;
            g_cbs[i].args[3] = a3; g_cbs[i].args[4] = a4;
            return;
        }
    }
    TM_WARN("orbit: callback queue full");
}

static void invoke_listener(uint32_t listener, int nargs, const uint32_t *a) {
    uint32_t vt = rd32(listener);
    uint32_t fn = vt ? rd32(vt) : 0;
    if (!fn) return;
    /* __thiscall: ecx = listener, args pushed right-to-left, callee cleans stack */
    uint32_t saved_ecx = g_ecx;
    g_ecx = listener;
    switch (nargs) {
    case 1: tm_call_guest(fn, 1, a[0]); break;
    case 2: tm_call_guest(fn, 2, a[0], a[1]); break;
    case 3: tm_call_guest(fn, 3, a[0], a[1], a[2]); break;
    case 4: tm_call_guest(fn, 4, a[0], a[1], a[2], a[3]); break;
    case 5: tm_call_guest(fn, 5, a[0], a[1], a[2], a[3], a[4]); break;
    default: tm_call_guest(fn, 0); break;
    }
    g_ecx = saved_ecx;
}

/* ------------------------------------------------ local savegame storage */
static void saves_dir(uint32_t prod, char *out, size_t cap) {
    char base[1024];
    snprintf(base, sizeof base, "%s/Saves", g_user_dir);
    mkdir(base, 0755);
    snprintf(out, cap, "%s/%u", base, prod);
    mkdir(out, 0755);
}

static void save_path(uint32_t prod, uint32_t id, const char *ext, char *out, size_t cap) {
    char dir[1060];
    saves_dir(prod, dir, sizeof dir);
    snprintf(out, cap, "%s/%u.%s", dir, id, ext);
}

typedef struct {
    int used;
    uint32_t prod, id;
    uint8_t *data;
    size_t size;
} orbit_reader;

typedef struct {
    int used;
    uint32_t prod, id;
    uint8_t *data;
    size_t size, cap;
    uint16_t name_w[128];
} orbit_writer;

typedef struct {
    int used;
    uint32_t prod, id, size;
    uint32_t name_guest; /* UTF-16LE string in guest memory */
} orbit_info;

#define MAX_RW 32
#define MAX_INFO 64
static orbit_reader g_readers[MAX_RW];
static orbit_writer g_writers[MAX_RW];
static orbit_info   g_infos[MAX_INFO];
static uint32_t     g_list_arr;

/* Handle encoding: 0x6F010000 + i (reader), 0x6F020000 + i (writer), 0x6F030000 + i (info), 0x6F040001 (ServerBox pipe) */
#define H_SESSION    0x6F000001u
#define H_READER     0x6F010000u
#define H_WRITER     0x6F020000u
#define H_INFO       0x6F030000u
#define H_ORBIT_PIPE 0x6F040001u

/* ------------------------------------------------ virtual Orbit ServerBox named pipe */
static pthread_mutex_t g_pipe_mu = PTHREAD_MUTEX_INITIALIZER;
static uint8_t  g_pipe_q[8192];
static uint32_t g_pipe_qlen;
static int      g_pipe_pend;
static uint32_t g_pipe_pbuf, g_pipe_pcap, g_pipe_pov;

static void pipe_signal_ov(uint32_t ov, uint32_t status, uint32_t bytes, int sig) {
    if (!ov) return;
    wr32(ov, status);
    wr32(ov + 4, bytes);
    uint32_t ev = rd32(ov + 16) & ~1u;
    tm_object *o = ev ? tm_handle_get(ev, TMO_EVENT) : NULL;
    if (o) {
        tm_sync_lock();
        o->signaled = sig;
        if (sig) tm_sync_wake(o);
        tm_sync_unlock();
    }
}

static void pipe_enqueue_locked(const uint8_t *data, uint32_t len) {
    if (g_pipe_qlen + len <= sizeof g_pipe_q) {
        memcpy(g_pipe_q + g_pipe_qlen, data, len);
        g_pipe_qlen += len;
    }
    if (g_pipe_pend && g_pipe_qlen > 0) {
        uint32_t k = g_pipe_qlen < g_pipe_pcap ? g_pipe_qlen : g_pipe_pcap;
        if (g_pipe_pbuf && k) memcpy(G2H(g_pipe_pbuf), g_pipe_q, k);
        memmove(g_pipe_q, g_pipe_q + k, g_pipe_qlen - k);
        g_pipe_qlen -= k;
        uint32_t ov = g_pipe_pov;
        g_pipe_pend = 0;
        pipe_signal_ov(ov, 0, k, 1);
    }
}

int ac2_orbit_is_pipe(uint32_t h) { return h == H_ORBIT_PIPE; }

int ac2_orbit_pipe_peek(uint32_t h, uint32_t avail_ptr) {
    if (h != H_ORBIT_PIPE) return 0;
    pthread_mutex_lock(&g_pipe_mu);
    uint32_t av = g_pipe_qlen;
    pthread_mutex_unlock(&g_pipe_mu);
    if (avail_ptr) wr32(avail_ptr, av);
    return 1; /* connected */
}

int ac2_orbit_pipe_read(uint32_t h, uint32_t buf, uint32_t n, uint32_t got, uint32_t ov) {
    if (h != H_ORBIT_PIPE) return -1;
    pthread_mutex_lock(&g_pipe_mu);
    if (g_pipe_qlen > 0) {
        uint32_t k = g_pipe_qlen < n ? g_pipe_qlen : n;
        if (buf && k) memcpy(G2H(buf), g_pipe_q, k);
        memmove(g_pipe_q, g_pipe_q + k, g_pipe_qlen - k);
        g_pipe_qlen -= k;
        pthread_mutex_unlock(&g_pipe_mu);
        if (got) wr32(got, k);
        pipe_signal_ov(ov, 0, k, 1);
        return 1;
    }
    g_pipe_pend = 1;
    g_pipe_pbuf = buf;
    g_pipe_pcap = n;
    g_pipe_pov  = ov;
    pthread_mutex_unlock(&g_pipe_mu);
    if (got) wr32(got, 0);
    pipe_signal_ov(ov, 0x00000103u /* STATUS_PENDING */, 0, 0);
    tm_set_last_error(997); /* ERROR_IO_PENDING */
    return 0;
}

/* Helper: call AC2's Object::GetID() (__thiscall 0x014D45E0) on the current guest thread. */
static uint32_t orbit_guest_get_id(uint32_t obj) {
    if (!obj) return 0;
    uint32_t saved_ecx = g_ecx, saved_eax = g_eax;
    g_ecx = obj;
    tm_call_guest(0x014D45E0u, 0);
    uint32_t id = g_eax;
    g_ecx = saved_ecx;
    g_eax = saved_eax;
    return id;
}

/* Helper: inspect an AC2 Handle<T> (ptr @ +0, flags @ +8, handle_id @ +0xC). */
static void orbit_handle_ids(uint32_t h, uint32_t *out_hid, uint32_t *out_gid) {
    uint32_t hid = 0, gid = 0;
    if (h >= 0x10000u && h != 0x0223DCECu) {
        hid = rd32(h + 0x0Cu);
        uint32_t obj = rd32(h) & (uint32_t)((int32_t)rd32(h + 8u) >> 31);
        if (obj >= 0x10000u) gid = orbit_guest_get_id(obj);
    }
    if (out_hid) *out_hid = hid;
    if (out_gid) *out_gid = gid;
}

static int orbit_id_match(uint32_t hid, uint32_t gid, uint32_t target) {
    return target != 0 && (hid == target || gid == target);
}

/* Resolve ServerBox msg 1 (id1 = scene/coordinator ID, id2 = output pin ID) to the
 * active MissionStep(s) subscribed to ServerBoxManager (0x022133A4 + 0x10).
 * Concrete MissionStepGameplay subclasses:
 *   0x01CD08B8 = MissionStepScene              (+0x11C scene, +0x120/+0x124/+0x128 outputs)
 *   0x01CD0E00 = MissionStepCoordinator        (+0x11C coord, +0x120/+0x124 outputs, +0x12C/+0x130 aux scene/out)
 *   0x01DDC7A8 = MissionStepWhiteRoomActivator (inherits MissionStepCoordinator)
 * Writes matching step IDs to out_steps and state values (3=Complete, 4=Fail) to out_vals. */
static int orbit_resolve_mission_steps(uint32_t id1, uint32_t id2, int def_val,
                                       uint32_t *out_steps, int *out_vals, int cap) {
    uint32_t sbm = rd32(0x022133A4u);
    if (!sbm || sbm < 0x10000u) return 0;
    uint32_t src = sbm + 0x10u;
    uint8_t in_disp = rd8(src + 0x10u);
    uint8_t use_cow = rd8(src + 0x11u);
    uint32_t arr = src + (use_cow ? 0x14u : 0x08u);
    uint32_t data = rd32(arr);
    uint32_t count = (rd32(arr + 4u) >> 16) & 0x3FFFu;
    int found = 0;
    TM_INFO("orbit:   sbm=%08X disp=%u cow=%u subscribers=%u (for %08X / %08X)",
            sbm, in_disp, use_cow, count, id1, id2);
    if (!data || count == 0 || count > 512) return 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t h = rd32(data + i * 4u);
        if (!h || h < 0x10000u) continue;
        uint32_t mask = (uint32_t)((int32_t)rd32(h + 8u) >> 31);
        uint32_t sink = rd32(h) & mask;
        if (!sink || sink < 0x10000u) continue;
        uint32_t step = sink - 0xE8u;
        uint32_t vt = rd32(step);
        uint32_t sid = orbit_guest_get_id(step);
        int is_scene = (vt == 0x01CD08B8u);
        int is_coord = (vt == 0x01CD0E00u || vt == 0x01DDC7A8u);
        if (!is_scene && !is_coord) {
            TM_INFO("orbit:   sub[%u] UNKNOWN vt=%08X step=%08X id=%08X", i, vt, step, sid);
            continue;
        }
        uint32_t chid = 0, cgid = 0, p1h = 0, p1g = 0, p2h = 0, p2g = 0, p3h = 0, p3g = 0;
        uint32_t axh = 0, axg = 0, axoh = 0, axog = 0;
        orbit_handle_ids(rd32(step + 0x11Cu), &chid, &cgid);
        orbit_handle_ids(rd32(step + 0x120u), &p1h, &p1g);
        orbit_handle_ids(rd32(step + 0x124u), &p2h, &p2g);
        if (is_scene) {
            orbit_handle_ids(rd32(step + 0x128u), &p3h, &p3g);
        } else {
            orbit_handle_ids(rd32(step + 0x12Cu), &axh, &axg);
            orbit_handle_ids(rd32(step + 0x130u), &axoh, &axog);
        }
        TM_TRACE("orbit:   step[%u] vt=%08X id=%08X child=%08X/%08X p1=%08X p2=%08X p3=%08X aux=%08X/%08X",
                i, vt, sid, chid, cgid, p1h ? p1h : p1g, p2h ? p2h : p2g,
                p3h ? p3h : p3g, axh ? axh : axg, axoh ? axoh : axog);
        if (!sid) continue;
        int child_match = orbit_id_match(chid, cgid, id1) ||
                          (is_coord && orbit_id_match(axh, axg, id1));
        if (!child_match && sid != id2) continue;
        int val = 0;
        int has_p1 = (p1h != 0 || p1g != 0);
        if (orbit_id_match(p1h, p1g, id2)) {
            val = 3; /* Complete */
        } else if (orbit_id_match(p2h, p2g, id2)) {
            val = 4; /* Fail */
        } else if ((is_scene && orbit_id_match(p3h, p3g, id2)) ||
                   (is_coord && orbit_id_match(axoh, axog, id2))) {
            continue; /* Local checkpoint/start pin handled in-engine */
        } else if (!has_p1) {
            val = def_val; /* CompletedOutput stripped in PC data; default Complete */
        } else {
            continue; /* Unrelated output pin on this scene/coordinator */
        }
        int dup = 0;
        for (int j = 0; j < found; j++) if (out_steps[j] == sid) dup = 1;
        if (!dup && found < cap) {
            out_steps[found] = sid;
            out_vals[found] = val;
            found++;
        }
    }
    return found;
}

int ac2_orbit_pipe_write(uint32_t h, uint32_t buf, uint32_t n, uint32_t put, uint32_t ov) {
    if (h != H_ORBIT_PIPE) return -1;
    if (buf && n > 0) {
        const uint8_t *p = G2H(buf);
        uint32_t off = 0;
        while (off + 5 <= n) {
            uint16_t plen = (uint16_t)((p[off] << 8) | p[off + 1]);
            uint16_t mid  = (uint16_t)((p[off + 3] << 8) | p[off + 4]);
            uint32_t flen = (uint32_t)plen + 5u;
            if (off + flen > n) break;
            if (mid == 1 && plen >= 16) {
                /* Msg 1: ServerBox mission-step gate (id1:8 = scene/coordinator, id2:8 = output).
                 * Resolve active MissionStep subscribers on ServerBoxManager (+0x10) so Msg 2
                 * carries the actual MissionStep::GetID() with val = 3 (complete), then Msg 4 ack. */
                static int sb_val = -1;
                if (sb_val < 0) { const char *e = getenv("AC_ORBIT_VAL"); sb_val = (e && *e) ? atoi(e) : 3; }
                uint32_t id1 = ((uint32_t)p[off+9] << 24) | ((uint32_t)p[off+10] << 16) |
                               ((uint32_t)p[off+11] << 8) | (uint32_t)p[off+12];
                uint32_t id2 = ((uint32_t)p[off+17] << 24) | ((uint32_t)p[off+18] << 16) |
                               ((uint32_t)p[off+19] << 8) | (uint32_t)p[off+20];
                uint32_t steps[16];
                int vals[16];
                int nsteps = orbit_resolve_mission_steps(id1, id2, sb_val, steps, vals, 16);
                if (nsteps == 0) { steps[0] = id2; vals[0] = sb_val; nsteps = 1; }
                uint8_t rep[16 * 23 + 21];
                uint32_t rlen = 0;
                for (int k = 0; k < nsteps; k++) {
                    /* Msg 2: len=18 (0x0012), flags=0, mid=0x0002, id1(8), step_id(8), val(u16 BE) */
                    uint8_t *m2 = rep + rlen;
                    m2[0] = 0x00; m2[1] = 0x12; m2[2] = 0x00; m2[3] = 0x00; m2[4] = 0x02;
                    memcpy(m2 + 5, p + off + 5, 8);
                    memset(m2 + 13, 0, 4);
                    m2[17] = (uint8_t)(steps[k] >> 24); m2[18] = (uint8_t)(steps[k] >> 16);
                    m2[19] = (uint8_t)(steps[k] >> 8);  m2[20] = (uint8_t)(steps[k]);
                    m2[21] = (uint8_t)((vals[k] >> 8) & 0xFF);
                    m2[22] = (uint8_t)(vals[k] & 0xFF);
                    rlen += 23;
                    TM_INFO("orbit: ServerBox msg 1 (%08X / %08X) -> msg 2(step=%08X, val=%d)",
                            id1, id2, steps[k], vals[k]);
                }
                /* Msg 4: len=16 (0x0010), flags=0, mid=0x0004, id1(8), id2(8) */
                uint8_t *m4 = rep + rlen;
                m4[0] = 0x00; m4[1] = 0x10; m4[2] = 0x00; m4[3] = 0x00; m4[4] = 0x04;
                memcpy(m4 + 5, p + off + 5, 16);
                rlen += 21;
                pthread_mutex_lock(&g_pipe_mu);
                pipe_enqueue_locked(rep, rlen);
                pthread_mutex_unlock(&g_pipe_mu);
            } else {
                TM_INFO("orbit: ServerBox msg %04X (len=%u)", mid, plen);
            }
            off += flen;
        }
    }
    if (put) wr32(put, n);
    pipe_signal_ov(ov, 0, n, 1);
    return 1;
}

int ac2_orbit_pipe_overlapped(uint32_t h, uint32_t ov, uint32_t out_n) {
    if (h != H_ORBIT_PIPE) return -1;
    uint32_t st = ov ? rd32(ov) : 0;
    uint32_t nb = ov ? rd32(ov + 4) : 0;
    if (out_n) wr32(out_n, nb);
    if (st == 0x00000103u) { tm_set_last_error(996); return 0; } /* ERROR_IO_INCOMPLETE */
    return 1;
}

/* ------------------------------------------------ __cdecl exports (always RET(val, 0)!) */
static void shim_MgOrbitdllGetSession(void) {
    TM_INFO("orbit: GetSession -> %08X", H_SESSION);
    RET(H_SESSION, 0);
}
static void shim_MgOrbitdllGetFakeSession(void) {
    TM_INFO("orbit: GetFakeSession -> %08X", H_SESSION);
    RET(H_SESSION, 0);
}
static void shim_MgOrbitdllUpdate(void) {
    /* Deliver any queued callbacks in FIFO order */
    for (int i = 0; i < MAX_CBS; i++) {
        if (g_cbs[i].used) {
            orbit_cb cb = g_cbs[i];
            g_cbs[i].used = 0;
            invoke_listener(cb.listener, cb.nargs, cb.args);
        }
    }
    RET(0, 0);
}
static void shim_MgOrbitdllGetRequestUniqueId(void) {
    RET(g_next_req_id++, 0);
}
static void shim_MgOrbitdllStartLauncher(void) {
    /* (session, productId, langCode, args, ...) -> 0 (already launched, do not exit) */
    TM_INFO("orbit: StartLauncher(prod=%u) -> 0 (continue)", ARG(1));
    RET(0, 0);
}
static void shim_MgOrbitdllGetLoginDetails(void) {
    /* (session, reqId, listener) -> callback(reqId, accountId_ascii, username_utf16, password_ascii) */
    uint32_t req = ARG(1), lst = ARG(2);
    static uint32_t s_acc, s_usr_w, s_pwd;
    if (!s_acc) {
        s_acc = tm_gstrdup("offline_player");
        s_usr_w = tm_gwstrdup_utf8("Ezio");
        s_pwd = tm_gstrdup("offline");
    }
    TM_INFO("orbit: GetLoginDetails(req=%u, listener=%08X)", req, lst);
    queue_cb(lst, 4, req, s_acc, s_usr_w, s_pwd, 0);
    RET(0, 0);
}
static void shim_MgOrbitdllGetOrbitServer(void) {
    /* (session, reqId, listener, a3, a4) -> callback(reqId, hPipe) */
    uint32_t req = ARG(1), lst = ARG(2);
    TM_INFO("orbit: GetOrbitServer(req=%u) -> pipe %08X (offline ServerBox)", req, H_ORBIT_PIPE);
    queue_cb(lst, 2, req, H_ORBIT_PIPE, 0, 0, 0);
    RET(0, 0);
}
static void shim_MgOrbitdllGetSavegameList(void) {
    /* (session, reqId, listener, productId) -> callback(reqId, infoPtrArray, count) */
    uint32_t req = ARG(1), lst = ARG(2), prod = ARG(3);
    char dir[1060];
    saves_dir(prod, dir, sizeof dir);
    /* Reset previous info entries */
    for (int i = 0; i < MAX_INFO; i++) {
        if (g_infos[i].used && g_infos[i].name_guest) tm_gfree(g_infos[i].name_guest);
        g_infos[i].used = 0;
        g_infos[i].name_guest = 0;
    }
    uint32_t handles[MAX_INFO];
    uint32_t count = 0;
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL && count < MAX_INFO) {
            unsigned id = 0;
            char tail[8] = {0};
            if (sscanf(de->d_name, "%u.%7s", &id, tail) == 2 && !strcmp(tail, "sav")) {
                char p[1200];
                snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
                struct stat st;
                if (stat(p, &st) == 0 && st.st_size > 0) {
                    orbit_info *inf = &g_infos[count];
                    inf->used = 1;
                    inf->prod = prod;
                    inf->id = id;
                    inf->size = (uint32_t)st.st_size;
                    inf->name_guest = tm_galloc(256);
                    memset(G2H(inf->name_guest), 0, 256);
                    /* Load sidecar name if present */
                    char np[1200];
                    save_path(prod, id, "name", np, sizeof np);
                    FILE *nf = fopen(np, "rb");
                    if (nf) {
                        size_t r = fread(G2H(inf->name_guest), 1, 254, nf);
                        (void)r;
                        fclose(nf);
                    } else {
                        char defn[32]; snprintf(defn, sizeof defn, "Save %u", id);
                        tm_u2w(defn, inf->name_guest, 127);
                    }
                    handles[count] = H_INFO + count;
                    count++;
                }
            }
        }
        closedir(d);
    }
    if (!g_list_arr) g_list_arr = tm_galloc(MAX_INFO * 4);
    for (uint32_t i = 0; i < count; i++) wr32(g_list_arr + 4 * i, handles[i]);
    TM_INFO("orbit: GetSavegameList(req=%u, prod=%u) -> %u saves", req, prod, count);
    queue_cb(lst, 3, req, g_list_arr, count, 0, 0);
    RET(0, 0);
}
static void shim_MgOrbitdllGetSavegameReader(void) {
    /* (session, reqId, listener, productId, saveId) -> callback(reqId, result, readerHandle) */
    uint32_t req = ARG(1), lst = ARG(2), prod = ARG(3), id = ARG(4);
    char p[1200];
    save_path(prod, id, "sav", p, sizeof p);
    FILE *f = fopen(p, "rb");
    if (!f) {
        TM_INFO("orbit: GetSavegameReader(prod=%u, id=%u) -> not found", prod, id);
        queue_cb(lst, 3, req, 1, 0, 0, 0); /* non-zero = error */
        RET(0, 0);
    }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    int slot = -1;
    for (int i = 0; i < MAX_RW; i++) if (!g_readers[i].used) { slot = i; break; }
    if (slot < 0 || sz < 0) {
        fclose(f);
        queue_cb(lst, 3, req, 1, 0, 0, 0);
        RET(0, 0);
    }
    g_readers[slot].used = 1;
    g_readers[slot].prod = prod;
    g_readers[slot].id = id;
    g_readers[slot].size = (size_t)sz;
    g_readers[slot].data = malloc((size_t)sz + 1);
    if (sz > 0) { size_t r = fread(g_readers[slot].data, 1, (size_t)sz, f); (void)r; }
    fclose(f);
    TM_INFO("orbit: GetSavegameReader(prod=%u, id=%u) -> %08X (%ld bytes)", prod, id, H_READER + slot, sz);
    queue_cb(lst, 3, req, 0, H_READER + (uint32_t)slot, 0, 0);
    RET(0, 0);
}
static void shim_MgOrbitdllGetSavegameWriter(void) {
    /* (session, reqId, listener, productId, saveId, ...) -> callback(reqId, result, writerHandle) */
    uint32_t req = ARG(1), lst = ARG(2), prod = ARG(3), id = ARG(4);
    int slot = -1;
    for (int i = 0; i < MAX_RW; i++) if (!g_writers[i].used) { slot = i; break; }
    if (slot < 0) { queue_cb(lst, 3, req, 1, 0, 0, 0); RET(0, 0); }
    memset(&g_writers[slot], 0, sizeof g_writers[slot]);
    g_writers[slot].used = 1;
    g_writers[slot].prod = prod;
    g_writers[slot].id = id;
    TM_INFO("orbit: GetSavegameWriter(prod=%u, id=%u) -> %08X", prod, id, H_WRITER + slot);
    queue_cb(lst, 3, req, 0, H_WRITER + (uint32_t)slot, 0, 0);
    RET(0, 0);
}
static void shim_MgOrbitdllRemoveSavegame(void) {
    /* (session, reqId, listener, productId, saveId) -> callback(reqId, ok) */
    uint32_t req = ARG(1), lst = ARG(2), prod = ARG(3), id = ARG(4);
    char p[1200];
    save_path(prod, id, "sav", p, sizeof p); unlink(p);
    save_path(prod, id, "name", p, sizeof p); unlink(p);
    TM_INFO("orbit: RemoveSavegame(prod=%u, id=%u)", prod, id);
    queue_cb(lst, 2, req, 1, 0, 0, 0);
    RET(0, 0);
}
static void shim_MgOrbitdllGetNetworkTraffic(void) {
    uint32_t req = ARG(1), lst = ARG(2);
    queue_cb(lst, 5, req, 0, 0, 0, 0);
    RET(0, 0);
}
static void shim_MgOrbitdllGetLocText(void) {
    /* (session, textId, defaultText) -> const wchar_t* */
    static uint32_t empty_w;
    if (!empty_w) { empty_w = tm_galloc(4); wr16(empty_w, 0); }
    RET(empty_w, 0);
}
static void shim_MgOrbitdllSaveGameReaderRead(void) {
    /* (reader, reqId, listener, offset, buf, len) -> callback(reqId, bytesRead) */
    uint32_t h = ARG(0), req = ARG(1), lst = ARG(2), off = ARG(3), buf = ARG(4), len = ARG(5);
    uint32_t idx = h - H_READER;
    uint32_t n = 0;
    if (idx < MAX_RW && g_readers[idx].used && off < g_readers[idx].size) {
        size_t avail = g_readers[idx].size - off;
        n = (uint32_t)(len < avail ? len : avail);
        if (buf && n) memcpy(G2H(buf), g_readers[idx].data + off, n);
    }
    TM_INFO("orbit: ReaderRead(%08X, off=%u, len=%u) -> %u", h, off, len, n);
    queue_cb(lst, 2, req, n, 0, 0, 0);
    RET(0, 0);
}
static void shim_MgOrbitdllSaveGameReaderClose(void) {
    uint32_t idx = ARG(0) - H_READER;
    if (idx < MAX_RW && g_readers[idx].used) {
        free(g_readers[idx].data);
        g_readers[idx].data = NULL;
        g_readers[idx].used = 0;
    }
    RET(0, 0);
}
static void shim_MgOrbitdllSaveGameWriterSetName(void) {
    /* (writer, const wchar_t *name) */
    uint32_t idx = ARG(0) - H_WRITER, wname = ARG(1);
    if (idx < MAX_RW && g_writers[idx].used && wname) {
        for (int i = 0; i < 127; i++) {
            uint16_t c = rd16(wname + 2u * (uint32_t)i);
            g_writers[idx].name_w[i] = c;
            if (!c) break;
        }
    }
    RET(1, 0);
}
static void shim_MgOrbitdllSaveGameWriterWrite(void) {
    /* (writer, reqId, listener, buf, len) -> callback(reqId, bytesWritten) */
    uint32_t h = ARG(0), req = ARG(1), lst = ARG(2), buf = ARG(3), len = ARG(4);
    uint32_t idx = h - H_WRITER;
    uint32_t wrote = 0;
    if (idx < MAX_RW && g_writers[idx].used && buf && len) {
        orbit_writer *w = &g_writers[idx];
        if (w->size + len > w->cap) {
            size_t ncap = (w->size + len) * 2;
            if (ncap < 4096) ncap = 4096;
            w->data = realloc(w->data, ncap);
            w->cap = ncap;
        }
        memcpy(w->data + w->size, G2H(buf), len);
        w->size += len;
        wrote = len;
    }
    TM_INFO("orbit: WriterWrite(%08X, len=%u) -> %u", h, len, wrote);
    queue_cb(lst, 2, req, wrote, 0, 0, 0);
    RET(0, 0);
}
static void shim_MgOrbitdllSaveGameWriterClose(void) {
    /* (writer, okFlag) */
    uint32_t idx = ARG(0) - H_WRITER;
    if (idx < MAX_RW && g_writers[idx].used) {
        orbit_writer *w = &g_writers[idx];
        char p[1200];
        save_path(w->prod, w->id, "sav", p, sizeof p);
        FILE *f = fopen(p, "wb");
        if (f) {
            if (w->data && w->size) fwrite(w->data, 1, w->size, f);
            fclose(f);
            TM_INFO("orbit: saved %s (%zu bytes)", p, w->size);
        }
        if (w->name_w[0]) {
            save_path(w->prod, w->id, "name", p, sizeof p);
            FILE *nf = fopen(p, "wb");
            if (nf) { fwrite(w->name_w, 2, 127, nf); fclose(nf); }
        }
        free(w->data);
        w->data = NULL;
        w->used = 0;
    }
    RET(1, 0);
}
static orbit_info *info_from_arg(uint32_t h) {
    /* AC2's GetSavegameList listener (sub_0050DF10) builds SavegameInfo wrappers
     * holding &listPtr[i] (pointer into g_list_arr), not the dereferenced value. */
    if (g_list_arr && h >= g_list_arr && h < g_list_arr + MAX_INFO * 4u && ((h - g_list_arr) & 3u) == 0)
        h = rd32(h);
    uint32_t idx = h - H_INFO;
    return (idx < MAX_INFO && g_infos[idx].used) ? &g_infos[idx] : NULL;
}
static void shim_MgOrbitdllSaveGameInfoGetName(void) {
    orbit_info *inf = info_from_arg(ARG(0));
    RET(inf ? inf->name_guest : 0, 0);
}
static void shim_MgOrbitdllSaveGameInfoGetProductId(void) {
    orbit_info *inf = info_from_arg(ARG(0));
    RET(inf ? inf->prod : 0xFFFFFFFFu, 0);
}
static void shim_MgOrbitdllSaveGameInfoGetSavegameId(void) {
    orbit_info *inf = info_from_arg(ARG(0));
    RET(inf ? inf->id : 0xFFFFFFFFu, 0);
}
static void shim_MgOrbitdllSaveGameInfoGetSize(void) {
    orbit_info *inf = info_from_arg(ARG(0));
    RET(inf ? inf->size : 0, 0);
}

static const tm_shim_def orbit_shims[] = {
#define O(n) TM_SHIM("ubiorbitapi_r2.dll", n)
    O(MgOrbitdllGetSession),
    O(MgOrbitdllGetFakeSession),
    O(MgOrbitdllUpdate),
    O(MgOrbitdllGetRequestUniqueId),
    O(MgOrbitdllStartLauncher),
    O(MgOrbitdllGetLoginDetails),
    O(MgOrbitdllGetOrbitServer),
    O(MgOrbitdllGetSavegameList),
    O(MgOrbitdllGetSavegameReader),
    O(MgOrbitdllGetSavegameWriter),
    O(MgOrbitdllRemoveSavegame),
    O(MgOrbitdllGetNetworkTraffic),
    O(MgOrbitdllGetLocText),
    O(MgOrbitdllSaveGameReaderRead),
    O(MgOrbitdllSaveGameReaderClose),
    O(MgOrbitdllSaveGameWriterSetName),
    O(MgOrbitdllSaveGameWriterWrite),
    O(MgOrbitdllSaveGameWriterClose),
    O(MgOrbitdllSaveGameInfoGetName),
    O(MgOrbitdllSaveGameInfoGetProductId),
    O(MgOrbitdllSaveGameInfoGetSavegameId),
    O(MgOrbitdllSaveGameInfoGetSize),
#undef O
};

void ac2_orbit_register(void) {
    tm_register_shims(orbit_shims, sizeof orbit_shims / sizeof orbit_shims[0]);
}
