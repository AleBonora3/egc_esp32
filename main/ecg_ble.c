#include "ecg_ble.h"
#include "ecg_sd.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "nvs_flash.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

// ESP-IDF 6.1 numera i quattro livelli da 0 a 3.
#if CONFIG_BT_NIMBLE_SM_LVL != 3 || CONFIG_BT_NIMBLE_SM_SC_ONLY != 1 || \
    !defined(CONFIG_BT_NIMBLE_SM_SC) || defined(CONFIG_BT_NIMBLE_SM_LEGACY) || \
    defined(CONFIG_BT_NIMBLE_SM_SC_DEBUG_KEYS) || CONFIG_BT_NIMBLE_MAX_CONNECTIONS != 1
#error "Verificare la configurazione NimBLE in sdkconfig.defaults"
#endif

void ble_store_config_init(void);

static const char name[] = "ECG-S3";
static uint8_t addr_type;
// Stato usato solo dal task NimBLE.
static uint16_t connection = BLE_HS_CONN_HANDLE_NONE;
static struct ble_npl_event forget_event;
static struct ble_npl_event advertise_event;
// Il task NimBLE pubblica la richiesta, la console la consuma una sola volta.
static atomic_int pending = BLE_HS_CONN_HANDLE_NONE;
static atomic_bool secure_link;

bool ecg_ble_connected_securely(void)
{
    return secure_link;
}

// NimBLE puo' salvare le chiavi prima di notificare ENC_CHANGE. Escludiamo
// anche dalla memoria persistente le LTK di sessioni non autenticate.
static ble_store_write_fn *write_bond;

static int store_secure(int type, const union ble_store_value *value)
{
    if ((type == BLE_STORE_OBJ_TYPE_OUR_SEC || type == BLE_STORE_OBJ_TYPE_PEER_SEC) &&
        value->sec.ltk_present &&
        (!value->sec.sc || !value->sec.authenticated || value->sec.key_size != 16)) {
        return BLE_HS_EREJECT;
    }
    return write_bond(type, value);
}

void ecg_ble_confirm(bool accept)
{
    int handle = atomic_exchange(&pending, BLE_HS_CONN_HANDLE_NONE);
    if (handle == BLE_HS_CONN_HANDLE_NONE) {
        puts("# BLE Nessun confronto in corso");
        return;
    }
    struct ble_sm_io reply = {.action = BLE_SM_IOACT_NUMCMP, .numcmp_accept = accept};
    int rc = ble_sm_inject_io(handle, &reply);
    if (!accept) {
        puts("# BLE Confronto rifiutato");
        ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
    } else if (rc != 0) {
        printf("# BLE Risposta non accettata (%d)\n", rc);
        ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
    } else {
        puts("# BLE Conferma inviata. Attendo esito.");
    }
}

// NimBLE verifica i permessi prima della callback.
static int read_status(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt,
                       void *arg)
{
    static const char status[] = "ECG-S3 L4";
    return os_mbuf_append(ctxt->om, status, sizeof(status) - 1) == 0
           ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

// Solo il task NimBLE invia indicazioni e gestisce la connessione.
// Il task SD attende la conferma prima di riutilizzare il pacchetto.
static uint16_t archive_handle;
static bool subscribed, authorized, awaiting_ack;
static struct ble_npl_event send_event;
static struct {
    TaskHandle_t task;
    uint8_t packet[253];
    uint16_t length, payload;
} tx;

static void complete_packet(bool ok)
{
    awaiting_ack = false;
    if (!ok) {
        authorized = false;
    }
    xTaskNotify(tx.task, ok ? 1 : 2, eSetValueWithOverwrite);
}

static void cancel_transfer(void)
{
    authorized = false;
    subscribed = false;
    if (awaiting_ack) {
        complete_packet(false);
    }
}

static void send_packet(struct ble_npl_event *event)
{
    if (authorized && secure_link && subscribed) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(tx.packet, tx.length);
        if (om && ble_gatts_indicate_custom(connection, archive_handle, om) == 0) {
            awaiting_ack = true;
            return;
        }
    }
    complete_packet(false);
}

bool ecg_ble_send(char kind, const void *data, size_t length)
{
    const uint8_t *bytes = data;
    tx.task = xTaskGetCurrentTaskHandle();
    do {
        size_t n = length < tx.payload ? length : tx.payload;
        tx.packet[0] = kind;
        if (n) {
            memcpy(tx.packet + 1, bytes, n);
            bytes += n;
        }
        tx.length = n + 1;
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &send_event);
        uint32_t result;
        // Anche il timeout ATT e la disconnessione sbloccano il task SD.
        if (!xTaskNotifyWait(0, UINT32_MAX, &result, portMAX_DELAY) || result != 1) {
            return false;
        }
        length -= n;
    } while (length);
    return true;
}

static int archive_request(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt,
                           void *arg)
{
    if (!secure_link || conn != connection || !subscribed) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    }
    uint8_t request[5];
    uint16_t length;
    if (ble_hs_mbuf_to_flat(ctxt->om, request, sizeof(request), &length) != 0 ||
        !((length == 1 && request[0] == 'L') || (length == 5 && request[0] == 'G'))) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    uint32_t id = 0;
    if (length == 5) {
        memcpy(&id, request + 1, sizeof(id));
    }
    uint16_t mtu = ble_att_mtu(conn);
    if (mtu < 23 || !ecg_sd_claim()) {
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    // Tre byte ATT e un byte per il tipo di messaggio.
    tx.payload = mtu > sizeof(tx.packet) + 3 ? sizeof(tx.packet) - 1 : mtu - 4;
    if (!ecg_sd_request(length == 1, id)) {
        ecg_sd_release();
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    authorized = true;
    return 0;
}

// UUID a 128 bit in ordine little-endian, come richiesto da NimBLE.
static const ble_uuid128_t service_uuid = BLE_UUID128_INIT(
    0xa2,0xf5,0x71,0x13,0x0b,0x88,0x01,0x95,0x41,0x49,0x54,0x79,0x01,0x00,0x64,0xec);
static const ble_uuid128_t status_uuid = BLE_UUID128_INIT(
    0xa2,0xf5,0x71,0x13,0x0b,0x88,0x01,0x95,0x41,0x49,0x54,0x79,0x02,0x00,0x64,0xec);
static const ble_uuid128_t archive_uuid = BLE_UUID128_INIT(
    0xa2,0xf5,0x71,0x13,0x0b,0x88,0x01,0x95,0x41,0x49,0x54,0x79,0x03,0x00,0x64,0xec);

static const struct ble_gatt_svc_def services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &service_uuid.u,
        .characteristics = (const struct ble_gatt_chr_def[]) {
            {
                .uuid = &status_uuid.u,
                .access_cb = read_status,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_READ_AUTHEN,
                .min_key_size = 16,
            },
            {
                .uuid = &archive_uuid.u,
                .access_cb = archive_request,
                .val_handle = &archive_handle,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                         BLE_GATT_CHR_F_WRITE_AUTHEN | BLE_GATT_CHR_F_INDICATE,
                .min_key_size = 16,
            },
            {0}
        },
    },
    {0}
};

static int gap_event(struct ble_gap_event *event, void *arg);

static void advertise(void)
{
    struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
    };
    int rc = ble_gap_adv_start(addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    if (rc != 0) {
        printf("# BLE Errore advertising (%d)\n", rc);
    } else {
        printf("# BLE Visibile come %s\n", name);
    }
}

static void advertise_after_forget(struct ble_npl_event *event)
{
    if (ble_hs_synced() && connection == BLE_HS_CONN_HANDLE_NONE && !ble_gap_adv_active()) {
        advertise();
    }
}

static void forget_bonds(struct ble_npl_event *event)
{
    if (!ble_hs_synced() || connection != BLE_HS_CONN_HANDLE_NONE) {
        puts("# BLE Chiudi la connessione o il tentativo di associazione e riprova BLE FORGET");
        return;
    }

    ble_addr_t peers[CONFIG_BT_NIMBLE_MAX_BONDS];
    int count = 0;
    int rc = ble_store_util_bonded_peers(peers, &count, CONFIG_BT_NIMBLE_MAX_BONDS);
    if (rc == 0 && count > 0) {
        // NimBLE richiede che l'advertising sia fermo per rimuovere i peer.
        if (ble_gap_adv_active()) {
            rc = ble_gap_adv_stop();
        }
        for (int i = 0; rc == 0 && i < count; ++i) {
            rc = ble_gap_unpair(&peers[i]);
        }
        if (rc == 0) {
            int remaining;
            rc = ble_store_util_bonded_peers(peers, &remaining, CONFIG_BT_NIMBLE_MAX_BONDS);
            if (rc == 0 && remaining != 0) {
                rc = BLE_HS_ESTORE_FAIL;
            }
        }
    }
    if (rc == 0) {
        printf("# BLE Bond cancellati (%d). Riassocia ECG-S3 da Windows.\n", count);
    } else {
        printf("# BLE Cancellazione bond incompleta (errore %d)\n", rc);
    }
    // Riavvia l'advertising in un evento distinto, come richiesto da NimBLE.
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &advertise_event);
}

void ecg_ble_forget_bonds(void)
{
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &forget_event);
}

static const char *disconnect_reason(int reason)
{
    switch (reason) {
    case BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM):
        return "chiusura dal dispositivo remoto";
    case BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL):
        return "chiusura locale";
    case BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO):
        return "timeout del collegamento radio";
    default:
        return "altro motivo NimBLE";
    }
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    uint16_t handle;
    struct ble_gap_conn_desc desc;
    int rc;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status != 0) {
            advertise();
            break;
        }
        puts("# BLE Dispositivo connesso. Avvio sicurezza L4.");
        handle = event->connect.conn_handle;
        connection = handle;
        rc = ble_gap_security_initiate(handle);
        if (rc != 0 && rc != BLE_HS_EALREADY) {
            printf("# BLE Avvio sicurezza fallito (%d)\n", rc);
            ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        break;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        handle = event->passkey.conn_handle;
        if (event->passkey.params.action != BLE_SM_IOACT_NUMCMP) {
            puts("# BLE Metodo di associazione non supportato");
            ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
            break;
        }
        pending = handle;
        printf("\n# BLE   CODICE DA CONFRONTARE   %06" PRIu32 "\n"
               "# BLE   Uguale sul PC?  y + Invio per confermare, n + Invio per rifiutare\n\n",
               event->passkey.params.numcmp);
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        pending = BLE_HS_CONN_HANDLE_NONE;
        handle = event->enc_change.conn_handle;
        if (event->enc_change.status == 0 && ble_gap_conn_find(handle, &desc) == 0 &&
            desc.sec_state.encrypted && desc.sec_state.authenticated && desc.sec_state.key_size == 16) {
            puts("# BLE L4 OK | cifratura attiva | MITM | 128 bit");
            secure_link = true;
        } else {
            secure_link = false;
            printf("# BLE L4 non raggiunto (stato %d)\n", event->enc_change.status);
            ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        break;
    case BLE_GAP_EVENT_REPEAT_PAIRING:
        // Un peer remoto non puo' sostituire automaticamente un bond esistente.
        puts("# BLE Bond gia' presente. Se rimosso da Windows, usa BLE FORGET dopo la disconnessione.");
        ble_gap_terminate(event->repeat_pairing.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        return BLE_GAP_REPEAT_PAIRING_IGNORE;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == archive_handle) {
            subscribed = event->subscribe.cur_indicate;
            if (!subscribed) {
                authorized = false;
            }
        }
        break;
    case BLE_GAP_EVENT_NOTIFY_TX:
        if (event->notify_tx.attr_handle == archive_handle && awaiting_ack &&
            event->notify_tx.status != 0) {
            complete_packet(event->notify_tx.status == BLE_HS_EDONE);
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        cancel_transfer();
        connection = BLE_HS_CONN_HANDLE_NONE;
        printf("# BLE Disconnesso %s L4 | %s (0x%03X)\n",
               secure_link ? "dopo" : "prima di",
               disconnect_reason(event->disconnect.reason), (unsigned)event->disconnect.reason);
        secure_link = false;
        pending = BLE_HS_CONN_HANDLE_NONE;
        advertise();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertise();
        break;
    }
    return 0;
}

static void on_sync(void)
{
    cancel_transfer();
    connection = BLE_HS_CONN_HANDLE_NONE;
    secure_link = false;
    pending = BLE_HS_CONN_HANDLE_NONE;
    ESP_ERROR_CHECK(ble_hs_util_ensure_addr(0));
    ESP_ERROR_CHECK(ble_hs_id_infer_auto(0, &addr_type));
    struct ble_hs_adv_fields fields = {
        .flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP,
        .name = (const uint8_t *)name, .name_len = sizeof(name) - 1, .name_is_complete = 1,
        .uuids128 = &service_uuid, .num_uuids128 = 1, .uuids128_is_complete = 1,
    };
    ESP_ERROR_CHECK(ble_gap_adv_set_fields(&fields));
    advertise();
}

static void host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void ecg_ble_init(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(nimble_port_init());
    ble_npl_event_init(&forget_event, forget_bonds, NULL);
    ble_npl_event_init(&advertise_event, advertise_after_forget, NULL);
    ble_npl_event_init(&send_event, send_packet, NULL);
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_DISPLAY_YESNO;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_store_config_init();
    write_bond = ble_hs_cfg.store_write_cb;
    ble_hs_cfg.store_write_cb = store_secure;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ESP_ERROR_CHECK(ble_svc_gap_device_name_set(name));
    ESP_ERROR_CHECK(ble_gatts_count_cfg(services));
    ESP_ERROR_CHECK(ble_gatts_add_svcs(services));
    nimble_port_freertos_init(host_task);
}
