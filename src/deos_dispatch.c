#include <deos/deos.h>
#include <deos/deos_dtc.h>
#include "deos_internal.h"
#include <zephyr/logging/log.h>
#include <errno.h>
#include <string.h>

LOG_MODULE_REGISTER(deos_dispatch, LOG_LEVEL_INF);



#include <deos/deos_registry.h>

/** @brief Sistem genelinde kullanilan ana cekirdek callback kayit tablosu (registry) */
static deos_registry_t core_registry;

/**
 * @brief Dispatcher (mesaj dagitim) tablosunu baslatir ve sifirlar.
 * 
 * Sistem ilk acildiginda cagirilir. Tablodaki tum slotlari bosaltir.
 * 
 * @return 0 Her zaman basarili.
 */
int deos_dispatch_init(void)
{
    deos_registry_init(&core_registry);
    LOG_DBG("Dispatcher registry initialized");
    return 0;
}

/**
 * @brief Belirli bir yerel mantiksal dugum icin mesaj isleyici (callback) kaydeder.
 * 
 * Eger tek bir STM32 icinde birden fazla dugum barindiriliyorsa (hosted nodes),
 * hangi dugumun bu komutu dinledigi 'local_node' ile belirtilir.
 * 
 * @param local_node    Komutu dinleyecek yerel dugum ID'si (orn: DEOS_NODE_MAIN_STM32).
 * @param message_class Mesaj sinifi (DEOS_CLASS_COMMAND, DEOS_CLASS_REQUEST vb.).
 * @param service       Servis ID'si (DEOS_SERVICE_TRACTION, DEOS_SERVICE_BRAKE vb.).
 * @param command       Komut kodu (orn: 0x01).
 * @param handler       Mesaj geldiginde tetiklenecek C/C++ fonksiyonu.
 * @param user_data     Fonksiyona parametre olarak gecilecek nesne/veri isaretcisi (opsiyonel).
 * 
 * @return 0 Basarili, -EINVAL Gecersiz handler, -EPERM Dugum yerel degil,
 *         -EEXIST Bu komut zaten kayitli, -ENOSPC Tablo tamamen dolu.
 */
int deos_register_handler_for_node(
    deos_node_id_t local_node,
    deos_message_class_t message_class,
    deos_service_id_t service,
    uint8_t command,
    deos_message_handler_t handler,
    void *user_data)
{
    if (!handler) {
        return -EINVAL;
    }

    if (!deos_is_local_node(local_node)) {
        return -EPERM;
    }

    int ret = deos_registry_register_for_node(
        &core_registry, local_node, message_class, service, command, handler, user_data);

    if (ret == 0) {
        LOG_DBG("Registered handler for Node: 0x%02X Class: 0x%X, Svc: 0x%X, Cmd: 0x%X",
                local_node, message_class, service, command);
    }

    return ret;
}

/**
 * @brief Varsayilan (birincil) yerel dugum icin mesaj isleyici kaydeder.
 * 
 * deos_register_handler_for_node() fonksiyonunun pratik bir sarmalayicisidir (wrapper).
 * Cihazin varsayilan node_id'sini sistem konfigürasyonundan otomatik alir.
 * 
 * @param message_class Mesaj sinifi (COMMAND, REQUEST vb.).
 * @param service       Servis ID'si (TRACTION, STEERING vb.).
 * @param command       Komut kodu.
 * @param handler       Tetiklenecek callback fonksiyonu.
 * @param user_data     Kullanici ozel verisi (opsiyonel).
 * 
 * @return 0 Basarili, negatif hata kodu basarisiz.
 */
int deos_register_handler(
    deos_message_class_t message_class,
    deos_service_id_t service,
    uint8_t command,
    deos_message_handler_t handler,
    void *user_data)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return -ENODEV;

    return deos_register_handler_for_node(
        config->node_id, message_class, service, command, handler, user_data);
}

int deos_register_telemetry_handler_for_node(
    deos_node_id_t local_node,
    deos_service_id_t service,
    uint8_t command,
    deos_telemetry_provider_t provider,
    void *user_data)
{
    if (!provider) {
        return -EINVAL;
    }

    if (!deos_is_local_node(local_node)) {
        return -EPERM;
    }

    int ret = deos_registry_register_telemetry_for_node(
        &core_registry, local_node, service, command, provider, user_data);

    if (ret == 0) {
        LOG_DBG("Registered telemetry provider for Node: 0x%02X Svc: 0x%X, Cmd: 0x%X",
                local_node, service, command);
    }

    return ret;
}

int deos_register_telemetry_handler(
    deos_service_id_t service,
    uint8_t command,
    deos_telemetry_provider_t provider,
    void *user_data)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return -ENODEV;

    return deos_register_telemetry_handler_for_node(
        config->node_id, service, command, provider, user_data);
}

int deos_register_command_handler_for_node(
    deos_node_id_t local_node,
    deos_service_id_t service,
    uint8_t command,
    deos_command_handler_t handler,
    void *user_data)
{
    if (!handler) {
        return -EINVAL;
    }

    if (!deos_is_local_node(local_node)) {
        return -EPERM;
    }

    int ret = deos_registry_register_command_for_node(
        &core_registry, local_node, service, command, handler, user_data);

    if (ret == 0) {
        LOG_DBG("Registered command handler for Node: 0x%02X Svc: 0x%X, Cmd: 0x%X",
                local_node, service, command);
    }

    return ret;
}

int deos_register_command_handler(
    deos_service_id_t service,
    uint8_t command,
    deos_command_handler_t handler,
    void *user_data)
{
    const struct deos_config *config = deos_get_config();
    if (!config) return -ENODEV;

    return deos_register_command_handler_for_node(
        config->node_id, service, command, handler, user_data);
}

const deos_registry_entry_t *deos_dispatch_find_entry(
    deos_node_id_t local_node,
    deos_message_class_t message_class,
    deos_service_id_t service,
    uint8_t command)
{
    return deos_registry_find_entry(
        &core_registry, local_node, message_class, service, command);
}

/**
 * @brief Tabloda belirli bir dugum ve komut icin kayitli olan isleyiciyi arar.
 * 
 * Genellikle testlerde veya dinamik kontrolde "bu komutu dinleyen fonksiyon var mi?"
 * diye sorgulamak icin kullanilir.
 * 
 * @param local_node    Aranan dugum ID'si.
 * @param message_class Aranan mesaj sinifi.
 * @param service       Aranan servis ID'si.
 * @param command       Aranan komut kodu.
 * @param out_user_data Kayitli user_data'yi disari aktarmak icin cikis gostericisi (opsiyonel).
 * 
 * @return Bulunursa fonksiyon isaretcisi, bulunamazsa NULL.
 */
deos_message_handler_t deos_dispatch_find_handler(
    deos_node_id_t local_node,
    deos_message_class_t message_class,
    deos_service_id_t service,
    uint8_t command,
    void **out_user_data)
{
    return deos_registry_find(
        &core_registry, local_node, message_class, service, command, out_user_data);
}

/**
 * @brief Bu mikrokontrolcuye (yerel dugumlere) ulasan bir paketi iceride isler.
 * 
 * Bu fonksiyon sirasiyla su asamalarla calisir:
 * 1. Cekirdek Ag Komutlari: PING veya PONG gibi DEOS altyapi mesajlari otomatik yanitlanir.
 * 2. Cekirdek Abonelik Komutlari: SUBSCRIBE / UNSUBSCRIBE telemetri istekleri islenir.
 * 3. Tani (Diagnostic) Komutlari: DTC sorgulama (DTC) veya temizleme (CLEAR_DTCS) yapilir.
 * 4. Uygulama Isleyicileri: Yukaridaki genel sistem mesajlari degilse, tablodaki uygulama
 *    callback'leri taranir. Eger mesaj Unicast ise ilk eslesmede cikar; Broadcast ise
 *    ayni islemci icindeki o yayini dinleyen tum yerel dugumlerin fonksiyonlarini cagirir.
 * 
 * @param msg Islenecek cozulmus DEOS mesaji.
 */
static void invoke_registry_entry(const deos_registry_entry_t *entry,
                                  const deos_message_t *msg,
                                  bool is_broadcast)
{
    if (!entry || !msg) {
        return;
    }

    switch (entry->kind) {
    case DEOS_HANDLER_RAW:
        if (entry->fn.raw) {
            entry->fn.raw(msg, entry->user_data);
        }
        break;

    case DEOS_HANDLER_TELEMETRY:
        /* Broadcast REQUESTs are ignored per DEOS v2.0 zero-exception rule */
        if (is_broadcast || !entry->fn.telemetry) {
            return;
        }
        {
            uint8_t out_buf[DEOS_MAX_PAYLOAD_LEN - 1];
            uint8_t out_len = 0;
            deos_result_t res = entry->fn.telemetry(msg, out_buf, &out_len, entry->user_data);
            if (out_len > (DEOS_MAX_PAYLOAD_LEN - 1)) {
                LOG_ERR("Telemetry provider overflow (%u B) for Svc: 0x%X Cmd: 0x%X",
                        out_len, msg->service, msg->command);
                deos_send_response(msg, DEOS_RESULT_INTERNAL_ERROR, NULL, 0);
                return;
            }
            deos_send_response(msg, res, (out_len > 0) ? out_buf : NULL, out_len);
        }
        break;

    case DEOS_HANDLER_COMMAND:
        if (!entry->fn.command) {
            return;
        }
        {
            uint8_t out_buf[DEOS_MAX_PAYLOAD_LEN - 1];
            uint8_t out_len = 0;
            deos_result_t res = entry->fn.command(msg, out_buf, &out_len, entry->user_data);
            if (!is_broadcast) {
                if (out_len > (DEOS_MAX_PAYLOAD_LEN - 1)) {
                    LOG_ERR("Command handler response overflow (%u B) for Svc: 0x%X Cmd: 0x%X",
                            out_len, msg->service, msg->command);
                    deos_send_response(msg, DEOS_RESULT_INTERNAL_ERROR, NULL, 0);
                    return;
                }
                deos_send_response(msg, res, (out_len > 0) ? out_buf : NULL, out_len);
            }
        }
        break;

    default:
        break;
    }
}

int deos_dispatch_local(const deos_message_t *msg)
{
    if (!msg) {
        return -EINVAL;
    }

    bool is_broadcast = (msg->destination == DEOS_NODE_GLOBAL_BROADCAST ||
                         msg->destination == DEOS_NODE_CAN_BROADCAST);

    /* Built-in SYSTEM Service Behaviour (v2.0 Pattern A) */
    if (msg->service == DEOS_SERVICE_SYSTEM) {
        if (msg->message_class == DEOS_CLASS_REQUEST) {
            switch (msg->command) {
            case DEOS_CMD_SYSTEM_STATE:
                deos_state_handle_get_state(msg);
                return 0;
            case DEOS_CMD_SYSTEM_NODE_INFO:
                deos_handle_node_info(msg);
                return 0;
            case DEOS_CMD_SYSTEM_PING:
                deos_handle_ping(msg);
                return 0;
            case DEOS_CMD_SYSTEM_SUBSCRIBE:
                deos_subscription_handle_subscribe(msg);
                return 0;
            case DEOS_CMD_SYSTEM_UNSUBSCRIBE:
                deos_subscription_handle_unsubscribe(msg);
                return 0;
            default:
                break; /* Allow app handlers (e.g. MODE) */
            }
        } else if (msg->message_class == DEOS_CLASS_COMMAND) {
            if (msg->command == DEOS_CMD_SYSTEM_STATE) {
                return deos_state_handle_set_state(msg);
            }
        }
        /* DEOS_CLASS_STATUS (HEARTBEAT) and DEOS_CLASS_RESPONSE fall through to app listeners */
    }

    /* Built-in DIAGNOSTIC Service Behaviour (v2.0 Pattern A) */
    if (msg->service == DEOS_SERVICE_DIAGNOSTIC) {
        if (msg->message_class == DEOS_CLASS_REQUEST && msg->command == DEOS_CMD_DIAG_DTC) {
            deos_dtc_handle_get_dtcs(msg);
            return 0;
        } else if (msg->message_class == DEOS_CLASS_COMMAND && msg->command == DEOS_CMD_DIAG_CLEAR_DTCS) {
            deos_dtc_handle_clear_dtcs(msg);
            return 0;
        } else if (msg->message_class == DEOS_CLASS_REQUEST && msg->command == DEOS_CMD_DIAG_NET_STATS) {
            deos_net_stats_handle_get(msg);
            return 0;
        }
    }

    /* Built-in OTA / Bootloader Service Behaviour (v2.0 Pattern A, Unicast-only) */
    if (msg->service == DEOS_SERVICE_OTA) {
        return deos_ota_handle_message(msg);
    }

    /* Broadcast REQUESTs are silently ignored per DEOS v2.0 zero-exception rule */
    if (is_broadcast && msg->message_class == DEOS_CLASS_REQUEST) {
        LOG_DBG("Ignoring broadcast REQUEST for Svc: 0x%X, Cmd: 0x%X",
                msg->service, msg->command);
        return 0;
    }

    /* Application Handlers via Registry (supports RAW, TELEMETRY, and COMMAND entries) */
    int matched = 0;
    if (is_broadcast) {
        for (int i = 0; i < DEOS_MAX_REGISTRY_HANDLERS; i++) {
            const deos_registry_entry_t *entry = &core_registry.entries[i];
            if (!entry->in_use) {
                continue;
            }
            if (entry->message_class == msg->message_class &&
                entry->service == msg->service &&
                entry->command == msg->command) {
                invoke_registry_entry(entry, msg, true);
                matched++;
            }
        }
    } else {
        const deos_registry_entry_t *entry = deos_registry_find_entry(
            &core_registry, msg->destination, msg->message_class,
            msg->service, msg->command);
        if (entry) {
            invoke_registry_entry(entry, msg, false);
            matched = 1;
        }
    }

    if (matched == 0) {
        LOG_DBG("No handler in registry for Class: 0x%X, Svc: 0x%X, Cmd: 0x%X",
                msg->message_class, msg->service, msg->command);
    }

    return 0;
}

/**
 * @brief Gelen bir mesaji dugumun rolune (Router veya Endpoint) gore dagitir.
 * 
 * - Eger cihaz bir Router (Yonlendirici) ise: Mesaj `deos_route_message()`'a gonderilir.
 *   Router hem yerel dugumleri kontrol eder hem de diger hatlara iletir (forward eder).
 * - Eger cihaz normal bir Uc Dugum (Endpoint) ise: Sadece mesaji yerel dugum ID'si
 *   veya Broadcast ile eslesiyorsa `deos_dispatch_local()` ile iceride isler; diger
 *   dugumlere ait mesajlari gormezden gelir.
 * 
 * @param msg                Islenecek cozulmus DEOS mesaji.
 * @param incoming_transport Mesajin bu mikrokontrolcuye geldigi fiziksel hat (CAN, LoRa vb.).
 */
void deos_dispatch(const deos_message_t *msg, deos_transport_t incoming_transport)
{
    if (!msg) {
        return;
    }

    const uint32_t frame_bytes = (uint32_t)DEOS_UNIVERSAL_HEADER_SIZE + msg->payload_len;
    if (incoming_transport != DEOS_TRANSPORT_LOCAL &&
        incoming_transport < DEOS_TRANSPORT_COUNT) {
        deos_net_stats_record_rx(incoming_transport, frame_bytes);
    }

    const struct deos_config *config = deos_get_config();
    if (config && config->router_enabled) {
        deos_route_message(msg, incoming_transport);
    } else {
        /* Non-router endpoint node: */
        if (incoming_transport == DEOS_TRANSPORT_LOCAL) {
            /* Outbound message originating locally */
            if (deos_is_local_node(msg->destination)) {
                /* Target is a local hosted node on this board */
                deos_dispatch_local(msg);
            } else if (msg->destination == DEOS_NODE_GLOBAL_BROADCAST || 
                       msg->destination == DEOS_NODE_CAN_BROADCAST) {
                /* Broadcast: deliver to local node AND transmit via physical CAN bus */
                deos_dispatch_local(msg);
                deos_transport_tx_fn_t can_tx = deos_router_get_transport(DEOS_TRANSPORT_CAN_FD);
                if (can_tx) {
                    if (can_tx(msg) == 0) {
                        deos_net_stats_record_tx(DEOS_TRANSPORT_CAN_FD, frame_bytes);
                    }
                } else {
                    deos_net_stats_record_drop_no_route(DEOS_TRANSPORT_CAN_FD);
                }
            } else {
                /* Unicast to external node: transmit via CAN-FD */
                deos_transport_tx_fn_t can_tx = deos_router_get_transport(DEOS_TRANSPORT_CAN_FD);
                if (can_tx) {
                    if (can_tx(msg) == 0) {
                        deos_net_stats_record_tx(DEOS_TRANSPORT_CAN_FD, frame_bytes);
                    }
                } else {
                    deos_net_stats_record_drop_no_route(DEOS_TRANSPORT_CAN_FD);
                    LOG_WRN("Endpoint drop: No CAN transport registered to send to 0x%02X", msg->destination);
                }
            }
        } else {
            /* Inbound message arriving from physical transport (CAN-FD) */
            if (deos_is_local_node(msg->destination) || 
                msg->destination == DEOS_NODE_GLOBAL_BROADCAST || 
                msg->destination == DEOS_NODE_CAN_BROADCAST) {
                deos_dispatch_local(msg);
            }
        }
    }
}

/**
 * @brief Cozulmus hazir bir mesaji dagitim sistemine besler (feed eder).
 * 
 * Dahili veya simule edilmis mesajlarin sisteme sokulmasi icin kullanilir.
 * 
 * @param msg       DEOS mesaji.
 * @param transport Mesajin geldigi hat.
 */
void deos_feed_message(const deos_message_t *msg, deos_transport_t transport)
{
    if (msg) {
        deos_dispatch(msg, transport);
    }
}

/**
 * @brief Fiziksel hattan gelen ham byte paketini (frame) sisteme besler.
 * 
 * CAN-FD, LoRa veya Ethernet suruculeri disaridan ham byte dizisi aldiklarinda
 * bu fonksiyonu cagirirlar.
 * Fonksiyon sirasiyla:
 * 1. Ham çerçeveyi (başlık, sürüm ve uzunluk) doğrular ve çözer (`deos_frame_decode`).
 * 2. Eger paket bozuksa DTC uretir (`DEOS_DTC_FRAME_DECODE_FAILED`).
 * 3. Paket saglamsa `deos_dispatch()` cagirarak yonlendirme/dagitim zincirini baslatir.
 * 
 * @param frame_data Ham byte dizisi.
 * @param frame_len  Ham verinin uzunlugu (bayt).
 * @param transport  Paketin geldigi donanim hatti (DEOS_TRANSPORT_CAN, UART_LORA vb.).
 * 
 * @return 0 Basarili, negatif hata kodu basarisiz / bozuk paket.
 */
int deos_feed_frame(const uint8_t *frame_data, size_t frame_len, deos_transport_t transport)
{
    if (!frame_data) {
        return -EINVAL;
    }

    deos_message_t msg;
    int ret = deos_frame_decode(frame_data, frame_len, &msg);
    if (ret != 0) {
        LOG_WRN("DEOS RX Error: Corrupt frame (%d) via %s", ret, deos_transport_name(transport));
        deos_net_stats_record_crc_error(transport);
        deos_dtc_raise(DEOS_DTC_FRAME_DECODE_FAILED, DEOS_DTC_SEVERITY_WARNING);
        return ret;
    }

    deos_dispatch(&msg, transport);
    return 0;
}
