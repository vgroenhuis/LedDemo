// A SpaceMouse over Bluetooth LE (see spacemouse.h): the board as HID-over-GATT host, with the NimBLE host that
// closer_ble already runs. One worker task does the slow steps one after the other (pairing, finding the HID service,
// subscribing to its reports); the Bluetooth task only reports what happens and decodes the input reports.
//
// The reports of a 3Dconnexion SpaceMouse (the same as over USB, as the WebHID code in MultiSim reads them):
//   report 1: 12 bytes, six signed 16-bit axes x, y, z, rx, ry, rz (or 6 bytes: x, y, z only, then report 2: rx, ry, rz)
//   report 3: the buttons, one bit each
// It sends reports while the cap moves and goes quiet when it is let go: no report for 0.6 s means "at rest".
#include "spacemouse.h"

#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "closer_ble.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "nvs.h"

void ble_store_config_init(void);

static const char *TAG = "spacemouse";

#define SEARCH_MS 30000          // how long "Pair" looks for a SpaceMouse in pairing mode
#define OP_TIMEOUT_MS 10000      // one GATT step (a read, a write, a discovery)
#define REST_US 600000           // no axis report for this long: the cap is at rest
#define MAX_FOUND 6
#define MAX_CHRS 24
#define MAX_DSCS 8
#define MAX_REPORTS 8
#define MAX_MAP 600

typedef enum { ST_OFF, ST_SEARCH, ST_WAIT, ST_CONNECTING, ST_SETUP, ST_CONNECTED } state_t;
static const char *STATE_NAMES[] = {"off", "searching", "waiting", "connecting", "setting_up", "connected"};

typedef enum { EV_SYNCED, EV_PAIR, EV_CONNECT_TO, EV_FORGET, EV_FOUND, EV_CONNECTED, EV_CONN_FAILED, EV_DISCONNECTED,
               EV_DISC_DONE } ev_type_t;
typedef struct {
    ev_type_t type;
    ble_addr_t addr;
    int value;                   // connection handle, or the reason it failed or ended
} ev_t;

typedef struct {
    ble_addr_t addr;
    char name[32];
    int8_t rssi;
    bool hid;
} found_t;

typedef struct {
    uint16_t handle;
    uint8_t id, len;
    uint8_t data[16];
} report_t;

static QueueHandle_t queue;
static SemaphoreHandle_t op_sem, enc_sem;
static SemaphoreHandle_t mx;            // the state below, between the Bluetooth task, the worker and the web server
#define LOCK() xSemaphoreTake(mx, portMAX_DELAY)
#define UNLOCK() xSemaphoreGive(mx)
static void (*changed_cb)(void);

static bool synced;
static uint8_t own_addr_type;
static volatile state_t state = ST_OFF;
static bool scanning;
static bool have_bond;
static ble_addr_t peer;                  // the paired SpaceMouse (its identity address)
static char name[40];
static char msg[96];
static uint16_t conn = BLE_HS_CONN_HANDLE_NONE;
static int64_t search_until;
static bool found_posted;
static int64_t retry_after;             // after a failed setup: no reconnect before this (uptime, µs)
static volatile int enc_status;

static found_t found[MAX_FOUND];
static int n_found;

static report_t reports[MAX_REPORTS];
static int n_reports;
static uint16_t battery_handle;
static int battery = -1;
static int16_t axes[6];
static uint32_t buttons;
static int64_t last_axis_us;
static uint32_t n_input, rate;
static uint8_t *report_map;
static int report_map_len;

// Names come from the device: keep them printable and safe inside a JSON string.
static void clean(char *s) {
    for (; *s; s++) if (*s == '"' || *s == '\\' || (unsigned char)*s < 32) *s = '_';
}

static void changed(void) { if (changed_cb) changed_cb(); }

static void set_msg(const char *m) {
    LOCK();
    snprintf(msg, sizeof msg, "%s", m);
    UNLOCK();
    ESP_LOGI(TAG, "%s", m);
    changed();
}

static void set_state(state_t s) {
    state = s;
    changed();
}

static void addr_str(const ble_addr_t *a, char *out) {
    sprintf(out, "%02x:%02x:%02x:%02x:%02x:%02x", a->val[5], a->val[4], a->val[3], a->val[2], a->val[1], a->val[0]);
}

static void post(ev_type_t type, const ble_addr_t *addr, int value) {
    ev_t e = {.type = type, .value = value};
    if (addr) e.addr = *addr;
    if (queue) xQueueSend(queue, &e, 0);
}

// ------------------------------------------------------------------ the paired device, in flash

static void bond_save(void) {
    nvs_handle_t h;
    if (nvs_open("spacemouse", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "addr", &peer, sizeof peer);
    nvs_set_str(h, "name", name);
    nvs_commit(h);
    nvs_close(h);
}

static void bond_load(void) {
    nvs_handle_t h;
    if (nvs_open("spacemouse", NVS_READONLY, &h) != ESP_OK) return;
    size_t n = sizeof peer;
    have_bond = nvs_get_blob(h, "addr", &peer, &n) == ESP_OK && n == sizeof peer;
    n = sizeof name;
    if (nvs_get_str(h, "name", name, &n) != ESP_OK) name[0] = 0;
    nvs_close(h);
}

static void bond_delete(void) {
    if (have_bond) ble_store_util_delete_peer(&peer);
    have_bond = false;
    nvs_handle_t h;
    if (nvs_open("spacemouse", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
}

// ------------------------------------------------------------------ input reports (in the Bluetooth task)

static bool contains_ci(const char *s, const char *what) {
    for (; *s; s++) {
        int i = 0;
        while (what[i] && tolower((unsigned char)s[i]) == what[i]) i++;
        if (!what[i]) return true;
    }
    return false;
}

static int16_t i16(const uint8_t *p) { return (int16_t)(p[0] | p[1] << 8); }

static void on_report(uint16_t handle, struct os_mbuf *om) {
    uint8_t d[16];
    uint16_t len = 0;
    ble_hs_mbuf_to_flat(om, d, sizeof d, &len);
    if (handle == battery_handle && battery_handle) {
        if (len) { battery = d[0]; changed(); }
        return;
    }
    LOCK();
    report_t *r = NULL;
    for (int i = 0; i < n_reports; i++) if (reports[i].handle == handle) r = &reports[i];
    if (r) {
        memcpy(r->data, d, len);
        r->len = len;
        n_input++;
        if (r->id == 1 && len >= 12) {
            for (int k = 0; k < 6; k++) axes[k] = i16(d + 2 * k);
            last_axis_us = esp_timer_get_time();
        } else if ((r->id == 1 || r->id == 2) && len >= 6) {
            for (int k = 0; k < 3; k++) axes[(r->id - 1) * 3 + k] = i16(d + 2 * k);
            last_axis_us = esp_timer_get_time();
        } else if (r->id == 0x17 && len >= 1) {     // battery strength (0-100), in the report map of the Wireless BT
            battery = d[0];
        } else if (r->id == 3) {
            uint32_t b = 0;
            for (int k = 0; k < len && k < 4; k++) b |= (uint32_t)d[k] << (8 * k);
            buttons = b;
        }
    }
    UNLOCK();
    if (r) changed();
}

// ------------------------------------------------------------------ the connection (Bluetooth task)

static int conn_event(struct ble_gap_event *ev, void *arg) {
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (ev->connect.status == 0) post(EV_CONNECTED, NULL, ev->connect.conn_handle);
        else post(EV_CONN_FAILED, NULL, ev->connect.status);
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        post(EV_DISCONNECTED, NULL, ev->disconnect.reason);
        xSemaphoreGive(enc_sem);          // (a setup waiting for encryption stops waiting)
        return 0;
    case BLE_GAP_EVENT_ENC_CHANGE:
        ESP_LOGI(TAG, "encryption: status %d", ev->enc_change.status);
        enc_status = ev->enc_change.status;
        xSemaphoreGive(enc_sem);
        return 0;
    case BLE_GAP_EVENT_NOTIFY_RX:
        on_report(ev->notify_rx.attr_handle, ev->notify_rx.om);
        return 0;
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        // The SpaceMouse lost our pairing (it was paired with something else in between): start afresh.
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(ev->repeat_pairing.conn_handle, &d) == 0) ble_store_util_delete_peer(&d.peer_id_addr);
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        if (ev->passkey.params.action == BLE_SM_IOACT_NUMCMP) {
            struct ble_sm_io io = {.action = BLE_SM_IOACT_NUMCMP, .numcmp_accept = 1};
            ble_sm_inject_io(ev->passkey.conn_handle, &io);
        } else ESP_LOGW(TAG, "the SpaceMouse asks for a passkey (action %d): not supported", ev->passkey.params.action);
        return 0;
    case BLE_GAP_EVENT_L2CAP_UPDATE_REQ:
    case BLE_GAP_EVENT_CONN_UPDATE_REQ:
        return 0;                         // whatever interval it asks for
    case BLE_GAP_EVENT_CONN_UPDATE: {
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(ev->conn_update.conn_handle, &d) == 0)
            ESP_LOGI(TAG, "interval %.2f ms, latency %d", d.conn_itvl * 1.25, d.conn_latency);
        return 0;
    }
    default:
        return 0;
    }
}

// ------------------------------------------------------------------ scanning (Bluetooth task)

static void found_add(const struct ble_gap_disc_desc *d, const struct ble_hs_adv_fields *f, bool hid) {
    char nm[32] = "";
    if (f->name && f->name_len) snprintf(nm, sizeof nm, "%.*s", f->name_len, (const char *)f->name);
    clean(nm);
    LOCK();
    int i;
    for (i = 0; i < n_found; i++) if (memcmp(found[i].addr.val, d->addr.val, 6) == 0) break;
    if (i == n_found && n_found < MAX_FOUND && (hid || nm[0])) n_found++;
    if (i < n_found) {
        found[i].addr = d->addr;
        found[i].rssi = d->rssi;
        found[i].hid |= hid;
        if (nm[0]) strcpy(found[i].name, nm);
    }
    UNLOCK();
}

static int disc_event(struct ble_gap_event *ev, void *arg) {
    if (ev->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        post(EV_DISC_DONE, NULL, ev->disc_complete.reason);
        return 0;
    }
    if (ev->type != BLE_GAP_EVENT_DISC) return 0;
    const struct ble_gap_disc_desc *d = &ev->disc;
    if (state == ST_WAIT) {                  // the paired one only: directed (to us) or not
        if (have_bond && memcmp(d->addr.val, peer.val, 6) == 0 && !found_posted) {
            found_posted = true;
            post(EV_FOUND, &d->addr, 0);
        }
        return 0;
    }
    if (state != ST_SEARCH) return 0;
    struct ble_hs_adv_fields f;
    if (ble_hs_adv_parse_fields(&f, d->data, d->length_data) != 0) return 0;
    bool hid = f.appearance_is_present && (f.appearance >> 6) == 0x0f;      // 0x03c0..0x03ff: HID devices
    for (int i = 0; i < f.num_uuids16; i++) hid |= ble_uuid_u16(&f.uuids16[i].u) == 0x1812;
    bool sm = f.name && f.name_len && f.name_len < 40 &&
              ({ char nm[40]; snprintf(nm, sizeof nm, "%.*s", f.name_len, (const char *)f.name); contains_ci(nm, "spacemouse"); });
    if (hid || sm) {
        found_add(d, &f, hid);
        changed();
    }
    if (sm && !found_posted) {
        found_posted = true;
        post(EV_FOUND, &d->addr, 0);
    }
    return 0;
}

static void scan_stop(void) {
    if (scanning) ble_gap_disc_cancel();
    scanning = false;
}

static void scan_start(bool search) {
    scan_stop();
    found_posted = false;
    // Searching: half of the time (a SpaceMouse in pairing mode, and its name from the scan response). Waiting for the
    // paired one to wake up: a tenth of the time, passive, so Wi-Fi keeps the radio most of the time.
    struct ble_gap_disc_params p = {.itvl = search ? 160 : 512, .window = search ? 80 : 48, .passive = !search,
                                    .filter_duplicates = search};
    int rc = ble_gap_disc(own_addr_type, search ? SEARCH_MS : BLE_HS_FOREVER, &p, disc_event, NULL);
    scanning = rc == 0;
    if (rc) ESP_LOGW(TAG, "scan failed (%d)", rc);
}

// ------------------------------------------------------------------ GATT steps, one at a time (worker task)

static int op_rc;
static struct ble_gatt_svc hid_svc, bat_svc, gap_svc;
static struct ble_gatt_chr chrs[MAX_CHRS];
static int n_chrs;
static struct ble_gatt_dsc dscs[MAX_DSCS];
static int n_dscs;
static uint8_t rbuf[MAX_MAP];
static int rlen;

static int finish(const struct ble_gatt_error *e) {
    op_rc = e->status == BLE_HS_EDONE ? 0 : e->status;
    xSemaphoreGive(op_sem);
    return 0;
}

static int run(int rc) {
    if (rc != 0) return rc;
    if (xSemaphoreTake(op_sem, pdMS_TO_TICKS(OP_TIMEOUT_MS)) != pdTRUE) return BLE_HS_ETIMEOUT;
    return op_rc;
}

static int svc_cb(uint16_t c, const struct ble_gatt_error *e, const struct ble_gatt_svc *s, void *arg) {
    if (e->status != 0) return finish(e);
    uint16_t u = s->uuid.u.type == BLE_UUID_TYPE_16 ? ble_uuid_u16(&s->uuid.u) : 0;
    if (u == 0x1812 && !hid_svc.start_handle) hid_svc = *s;
    if (u == 0x180f && !bat_svc.start_handle) bat_svc = *s;
    if (u == 0x1800 && !gap_svc.start_handle) gap_svc = *s;
    return 0;
}

static int chr_cb(uint16_t c, const struct ble_gatt_error *e, const struct ble_gatt_chr *ch, void *arg) {
    if (e->status != 0) return finish(e);
    if (n_chrs < MAX_CHRS) chrs[n_chrs++] = *ch;
    return 0;
}

static int dsc_cb(uint16_t c, const struct ble_gatt_error *e, uint16_t chr, const struct ble_gatt_dsc *d, void *arg) {
    if (e->status != 0) return finish(e);
    if (n_dscs < MAX_DSCS) dscs[n_dscs++] = *d;
    return 0;
}

static int read_cb(uint16_t c, const struct ble_gatt_error *e, struct ble_gatt_attr *a, void *arg) {
    if (e->status == 0 && a) {           // (a long read: one piece at a time, then BLE_HS_EDONE)
        int n = OS_MBUF_PKTLEN(a->om);
        int at = a->offset;
        if (at < MAX_MAP) {
            if (at + n > MAX_MAP) n = MAX_MAP - at;
            os_mbuf_copydata(a->om, 0, n, rbuf + at);
            if (at + n > rlen) rlen = at + n;
        }
        if (!(bool)(uintptr_t)arg) return finish(e);     // a single read: done
        return 0;
    }
    return finish(e);
}

static int write_cb(uint16_t c, const struct ble_gatt_error *e, struct ble_gatt_attr *a, void *arg) { return finish(e); }

static int read_attr(uint16_t h, bool long_read) {
    rlen = 0;
    if (long_read) return run(ble_gattc_read_long(conn, h, 0, read_cb, (void *)1));
    return run(ble_gattc_read(conn, h, read_cb, (void *)0));
}

static uint16_t chr_u16(const struct ble_gatt_chr *c) {
    return c->uuid.u.type == BLE_UUID_TYPE_16 ? ble_uuid_u16(&c->uuid.u) : 0;
}

// The descriptors of chrs[i] (they sit between its value and the next characteristic).
static int find_dscs(int i, uint16_t svc_end) {
    n_dscs = 0;
    uint16_t end = i + 1 < n_chrs && chrs[i + 1].def_handle <= svc_end ? chrs[i + 1].def_handle - 1 : svc_end;
    if (chrs[i].val_handle >= end) return 0;
    // NimBLE wants the value handle itself here and starts looking one after it (1.18.0 passed value + 1 and so
    // missed the first descriptor: no subscription, "No input reports found").
    return run(ble_gattc_disc_all_dscs(conn, chrs[i].val_handle, end, dsc_cb, NULL));
}

static int subscribe(uint16_t cccd) {
    uint8_t on[2] = {1, 0};
    return run(ble_gattc_write_flat(conn, cccd, on, 2, write_cb, NULL));
}

static int discover_chrs(const struct ble_gatt_svc *s) {
    n_chrs = 0;
    return run(ble_gattc_disc_all_chrs(conn, s->start_handle, s->end_handle, chr_cb, NULL));
}

// After connecting: encrypt (pair the first time), then find the input reports and subscribe to them.
static bool setup(void) {
    xSemaphoreTake(enc_sem, 0);
    enc_status = -1;
    int rc = ble_gap_security_initiate(conn);
    if (rc != 0 && rc != BLE_HS_EALREADY) { set_msg("Could not start pairing"); return false; }
    struct ble_gap_conn_desc d;
    bool ok = xSemaphoreTake(enc_sem, pdMS_TO_TICKS(30000)) == pdTRUE && ble_gap_conn_find(conn, &d) == 0 &&
              d.sec_state.encrypted;
    if (!ok) {
        if (enc_status == BLE_HS_ERR_HCI_BASE + BLE_ERR_PINKEY_MISSING) {
            bond_delete();       // it was paired with something else since: our keys are no good any more
            set_msg("The SpaceMouse no longer knows this board: put it in pairing mode and press Pair");
        } else if (enc_status > 0) {
            char m[64];
            snprintf(m, sizeof m, "Pairing failed (error %d)", enc_status);
            set_msg(m);
        } else set_msg("Pairing failed: is the SpaceMouse in pairing mode?");
        return false;
    }
    if (have_bond && memcmp(peer.val, d.peer_id_addr.val, 6) != 0) ble_store_util_delete_peer(&peer);   // a new one
    peer = d.peer_id_addr;
    have_bond = d.sec_state.bonded;

    memset(&hid_svc, 0, sizeof hid_svc);
    memset(&bat_svc, 0, sizeof bat_svc);
    memset(&gap_svc, 0, sizeof gap_svc);
    if ((rc = run(ble_gattc_disc_all_svcs(conn, svc_cb, NULL))) != 0 || !hid_svc.start_handle) {
        set_msg(rc ? "Could not read its services" : "No HID service: not a SpaceMouse?");
        return false;
    }
    // Its name (a reconnect from a directed advertisement carries none)
    if (gap_svc.start_handle && discover_chrs(&gap_svc) == 0)
        for (int i = 0; i < n_chrs; i++)
            if (chr_u16(&chrs[i]) == 0x2a00 && read_attr(chrs[i].val_handle, false) == 0 && rlen) {
                LOCK();
                snprintf(name, sizeof name, "%.*s", rlen, (const char *)rbuf);
                clean(name);
                UNLOCK();
            }
    if (have_bond) bond_save();

    if ((rc = discover_chrs(&hid_svc)) != 0) { set_msg("Could not read the HID service"); return false; }
    struct ble_gatt_chr *hid_chrs = chrs;       // (the battery service below reuses chrs[] afterwards)
    int n_hid = n_chrs;
    LOCK();
    n_reports = 0;
    UNLOCK();
    for (int i = 0; i < n_hid; i++) {
        uint16_t u = chr_u16(&hid_chrs[i]);
        if (u == 0x2a4b && read_attr(hid_chrs[i].val_handle, true) == 0) {      // the report map (for /api/spacemouse?map=1)
            uint8_t *m = malloc(rlen);
            if (m) {
                memcpy(m, rbuf, rlen);
                LOCK();
                uint8_t *old = report_map;
                report_map = m;
                report_map_len = rlen;
                UNLOCK();
                free(old);
            }
        }
        if (u != 0x2a4d || !(hid_chrs[i].properties & BLE_GATT_CHR_PROP_NOTIFY)) continue;
        if (find_dscs(i, hid_svc.end_handle) != 0) continue;
        uint16_t cccd = 0, ref = 0;
        for (int k = 0; k < n_dscs; k++) {
            uint16_t du = dscs[k].uuid.u.type == BLE_UUID_TYPE_16 ? ble_uuid_u16(&dscs[k].uuid.u) : 0;
            if (du == 0x2902) cccd = dscs[k].handle;
            if (du == 0x2908) ref = dscs[k].handle;
        }
        uint8_t id = 0, type = 1;
        if (ref && read_attr(ref, false) == 0 && rlen >= 2) { id = rbuf[0]; type = rbuf[1]; }
        if (type != 1 || !cccd) continue;              // input reports only
        LOCK();
        if (n_reports < MAX_REPORTS) reports[n_reports++] = (report_t){.handle = hid_chrs[i].val_handle, .id = id};
        UNLOCK();
        if (subscribe(cccd) != 0) ESP_LOGW(TAG, "could not subscribe to report %d", id);
        else ESP_LOGI(TAG, "report %d on handle %d", id, hid_chrs[i].val_handle);
    }
    if (!n_reports) { set_msg("No input reports found"); return false; }

    battery_handle = 0;
    if (bat_svc.start_handle && discover_chrs(&bat_svc) == 0)
        for (int i = 0; i < n_chrs; i++) {
            if (chr_u16(&chrs[i]) != 0x2a19) continue;
            if (read_attr(chrs[i].val_handle, false) == 0 && rlen) battery = rbuf[0];
            battery_handle = chrs[i].val_handle;
            if (chrs[i].properties & BLE_GATT_CHR_PROP_NOTIFY && find_dscs(i, bat_svc.end_handle) == 0)
                for (int k = 0; k < n_dscs; k++)
                    if (dscs[k].uuid.u.type == BLE_UUID_TYPE_16 && ble_uuid_u16(&dscs[k].uuid.u) == 0x2902)
                        subscribe(dscs[k].handle);
        }
    set_msg(have_bond ? "" : "Connected, but the pairing was not stored");
    return true;
}

// ------------------------------------------------------------------ the worker

static void connect_to(const ble_addr_t *a) {
    scan_stop();
    // 15 to 30 ms between packets: smooth enough for a 3D view, and Wi-Fi keeps most of the radio's time.
    struct ble_gap_conn_params cp = {.scan_itvl = 16, .scan_window = 16, .itvl_min = 12, .itvl_max = 24, .latency = 0,
                                     .supervision_timeout = 400, .min_ce_len = 0, .max_ce_len = 0};
    int rc = ble_gap_connect(own_addr_type, a, 10000, &cp, conn_event, NULL);
    if (rc) {
        ESP_LOGW(TAG, "connect failed (%d)", rc);
        post(EV_CONN_FAILED, NULL, rc);
    }
    set_state(ST_CONNECTING);
}

// Back to the right kind of waiting: for the paired one, or nothing.
static void idle(void) {
    if (have_bond) { set_state(ST_WAIT); if (synced) scan_start(false); }
    else { scan_stop(); set_state(ST_OFF); }
}

// Without Bluetooth: forget the connection state, keep the pairing.
static void idle_off(void) {
    set_state(have_bond ? ST_WAIT : ST_OFF);
}

static void worker(void *arg) {
    state_t before_connect = ST_OFF;
    int64_t last_rate = esp_timer_get_time();
    uint32_t rate_from = 0;
    for (;;) {
        ev_t e;
        if (xQueueReceive(queue, &e, pdMS_TO_TICKS(100)) == pdTRUE) {
            // Bluetooth off (switched off, or stopped for an update's download): no Bluetooth calls at all.
            if (!closer_ble_running() && e.type != EV_SYNCED) {
                if (state != ST_OFF && state != ST_WAIT) { scanning = false; conn = BLE_HS_CONN_HANDLE_NONE; idle_off(); }
                if (e.type == EV_PAIR || e.type == EV_FORGET || e.type == EV_CONNECT_TO)
                    set_msg(closer_ble_enabled() ? "Bluetooth is stopped for an update" : "Bluetooth is off (Wi-Fi settings page)");
                continue;
            }
            switch (e.type) {
            case EV_SYNCED:
                synced = true;
                if (state == ST_OFF || state == ST_WAIT) idle();
                break;
            case EV_PAIR:
                if (!synced) { set_msg("Bluetooth is not ready yet: try again in a moment"); break; }
                if (state == ST_SEARCH) { set_msg("Search stopped"); idle(); break; }
                if (state == ST_CONNECTED || state == ST_SETUP) ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
                LOCK();
                n_found = 0;
                UNLOCK();
                search_until = esp_timer_get_time() + SEARCH_MS * 1000LL;
                set_state(ST_SEARCH);
                set_msg("");
                scan_start(true);
                break;
            case EV_CONNECT_TO:
                if (state != ST_SEARCH && state != ST_OFF && state != ST_WAIT) break;
                if (state != ST_SEARCH) search_until = 0;
                before_connect = ST_SEARCH;
                connect_to(&e.addr);
                break;
            case EV_FOUND:
                if (state != ST_SEARCH && state != ST_WAIT) break;
                if (state == ST_WAIT && esp_timer_get_time() < retry_after) { found_posted = false; break; }
                before_connect = state;
                connect_to(&e.addr);
                break;
            case EV_FORGET:
                if (state == ST_CONNECTED || state == ST_SETUP || state == ST_CONNECTING) {
                    if (conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
                    else ble_gap_conn_cancel();
                }
                bond_delete();
                name[0] = 0;
                battery = -1;
                set_msg("Forgotten");
                idle();
                break;
            case EV_CONNECTED:
                conn = e.value;
                set_state(ST_SETUP);
                if (setup()) set_state(ST_CONNECTED);
                else {
                    retry_after = esp_timer_get_time() + 10000000LL;      // not in a tight loop
                    if (conn != BLE_HS_CONN_HANDLE_NONE && closer_ble_running())
                        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
                }
                break;
            case EV_CONN_FAILED:
                if (state != ST_CONNECTING) break;
                if (before_connect == ST_SEARCH && esp_timer_get_time() < search_until) {
                    set_state(ST_SEARCH);
                    set_msg("Could not connect; still looking");
                    scan_start(true);
                } else idle();
                break;
            case EV_DISCONNECTED:
                conn = BLE_HS_CONN_HANDLE_NONE;
                LOCK();
                memset(axes, 0, sizeof axes);
                buttons = 0;
                n_reports = 0;
                UNLOCK();
                battery_handle = 0;
                if (e.value != BLE_HS_ERR_HCI_BASE + BLE_ERR_CONN_TERM_LOCAL && state == ST_CONNECTED)
                    set_msg("The SpaceMouse went to sleep or out of range: move it to wake it");
                if (state != ST_SEARCH) idle();
                break;
            case EV_DISC_DONE:
                scanning = false;
                if (state == ST_SEARCH) {
                    set_msg(n_found ? "No SpaceMouse found by name: pick one of the devices below, or search again"
                                    : "No SpaceMouse found: put it in Bluetooth pairing mode (see its manual), then search again");
                    idle();
                } else if (state == ST_WAIT) scan_start(false);
                break;
            }
        }
        int64_t now = esp_timer_get_time();
        // At rest: it stops sending when the cap is let go, so its last report may not be all zeros.
        bool rest = false;
        LOCK();
        if (last_axis_us && now - last_axis_us > REST_US) {
            for (int k = 0; k < 6; k++) rest |= axes[k] != 0;
            memset(axes, 0, sizeof axes);
            last_axis_us = 0;
        }
        UNLOCK();
        if (rest) changed();
        if (now - last_rate >= 1000000) {
            uint32_t r = n_input - rate_from;
            rate_from = n_input;
            last_rate = now;
            if (r != rate) { rate = r; changed(); }
        }
    }
}

// ------------------------------------------------------------------ hooks into closer_ble, public functions

static void before_start(void) {
    // "Just Works" pairing with bonding (the SpaceMouse has no display or keys); keys kept in flash (NVS).
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_store_config_init();
}

static void on_sync(uint8_t addr_type) {
    own_addr_type = addr_type;
    post(EV_SYNCED, NULL, 0);
}

void spacemouse_init(void (*on_change)(void)) {
    changed_cb = on_change;
    mx = xSemaphoreCreateMutex();
    queue = xQueueCreate(8, sizeof(ev_t));
    op_sem = xSemaphoreCreateBinary();
    enc_sem = xSemaphoreCreateBinary();
    bond_load();
    if (have_bond) state = ST_WAIT;
    closer_ble_set_host_hooks(before_start, on_sync);
    xTaskCreate(worker, "spacemouse", 4096, NULL, 4, NULL);
}

void spacemouse_pair(void) { post(EV_PAIR, NULL, 0); }
void spacemouse_forget(void) { post(EV_FORGET, NULL, 0); }
bool spacemouse_connected(void) { return state == ST_CONNECTED; }

void spacemouse_connect_to(const char *text) {
    unsigned v[6];
    if (sscanf(text, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return;
    uint8_t val[6] = {v[5], v[4], v[3], v[2], v[1], v[0]};
    LOCK();
    ble_addr_t a = {0};
    bool known = false;
    for (int i = 0; i < n_found; i++) if (memcmp(found[i].addr.val, val, 6) == 0) { a = found[i].addr; known = true; }
    UNLOCK();
    if (known) post(EV_CONNECT_TO, &a, 0);
}

int spacemouse_report_map(char *out, size_t len) {
    int n = 0;
    LOCK();
    for (int i = 0; i < report_map_len && n + 3 < (int)len; i++) n += sprintf(out + n, "%02x", report_map[i]);
    UNLOCK();
    out[n] = 0;
    return n;
}

int spacemouse_json(char *out, size_t len) {
    char a[18] = "";
    if (have_bond) addr_str(&peer, a);
    int n;
    LOCK();
    n = snprintf(out, len, "{\"sm\":1,\"ble\":\"%s\",\"state\":\"%s\",\"name\":\"%s\",\"addr\":\"%s\",\"msg\":\"%s\",\"battery\":%d,"
                 "\"axes\":[%d,%d,%d,%d,%d,%d],\"buttons\":%lu,\"rate\":%lu,\"map\":%d,\"raw\":[",
                 synced && closer_ble_running() ? "ready" : closer_ble_running() ? "starting" : "off", STATE_NAMES[state], name, a, msg, state == ST_CONNECTED ? battery : -1, axes[0], axes[1], axes[2],
                 axes[3], axes[4], axes[5], (unsigned long)buttons, (unsigned long)rate, report_map_len);
    for (int i = 0; i < n_reports && n < (int)len - 60; i++) {
        n += snprintf(out + n, len - n, "%s{\"id\":%d,\"hex\":\"", i ? "," : "", reports[i].id);
        for (int k = 0; k < reports[i].len && n < (int)len - 40; k++) n += snprintf(out + n, len - n, "%02x", reports[i].data[k]);
        n += snprintf(out + n, len - n, "\"}");
    }
    n += snprintf(out + n, len - n, "],\"found\":[");
    if (state == ST_SEARCH || state == ST_CONNECTING || state == ST_OFF)
        for (int i = 0; i < n_found && n < (int)len - 100; i++) {
            char fa[18];
            addr_str(&found[i].addr, fa);
            n += snprintf(out + n, len - n, "%s{\"addr\":\"%s\",\"name\":\"%s\",\"rssi\":%d,\"hid\":%s}", i ? "," : "", fa,
                          found[i].name, found[i].rssi, found[i].hid ? "true" : "false");
        }
    UNLOCK();
    n += snprintf(out + n, len - n, "]}");
    return n < (int)len ? n : (int)len - 1;
}
