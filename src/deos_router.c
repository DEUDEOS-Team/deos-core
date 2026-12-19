#include "deos_internal.h"
#include <deos/deos.h>
#include <deos/deos_fault.h>
#include <deos/deos_frame.h>
#include <deos/deos_state.h>
#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(deos_router, LOG_LEVEL_INF);

#define DEOS_ROUTER_MAX_DISPATCH_CTX 8

struct deos_router_dispatch_ctx {
  bool in_use;
  k_tid_t tid;
  deos_transport_t incoming_transport;
  deos_node_id_t destination;
  deos_service_id_t service;
  uint8_t command;
  uint8_t payload_len;
  uint8_t payload[DEOS_MAX_PAYLOAD_LEN];
};

/* Registry for transport TX callbacks */
static deos_transport_tx_fn_t transport_tx_registry[DEOS_TRANSPORT_COUNT];

/* Application-defined routing policy lookup */
static deos_router_lookup_fn_t app_route_lookup = NULL;

/* Optional application-defined ingress filter (source binding & command ACL) */
static deos_router_filter_fn_t app_ingress_filter = NULL;

/* Optional promiscuous traffic-mirror transport (e.g. DEOS_TRANSPORT_USB_CDC) */
static deos_transport_t mirror_transport = DEOS_TRANSPORT_UNKNOWN;

/* Per-thread active external dispatch context for Split Horizon re-broadcast protection */
static struct deos_router_dispatch_ctx dispatch_ctx_table[DEOS_ROUTER_MAX_DISPATCH_CTX];
static struct k_spinlock dispatch_ctx_lock;

static bool get_current_dispatch_ctx(struct deos_router_dispatch_ctx *out) {
  if (k_is_in_isr()) {
    return false;
  }
  k_tid_t tid = k_current_get();
  if (tid == NULL) {
    return false;
  }

  bool found = false;
  k_spinlock_key_t key = k_spin_lock(&dispatch_ctx_lock);
  for (int i = 0; i < DEOS_ROUTER_MAX_DISPATCH_CTX; i++) {
    if (dispatch_ctx_table[i].in_use && dispatch_ctx_table[i].tid == tid) {
      if (out != NULL) {
        *out = dispatch_ctx_table[i];
      }
      found = true;
      break;
    }
  }
  k_spin_unlock(&dispatch_ctx_lock, key);
  return found;
}

static int dispatch_local_with_ctx(const deos_message_t *msg,
                                   deos_transport_t incoming_transport) {
  if (incoming_transport == DEOS_TRANSPORT_LOCAL || k_is_in_isr()) {
    return deos_dispatch_local(msg);
  }

  k_tid_t tid = k_current_get();
  if (tid == NULL) {
    return deos_dispatch_local(msg);
  }

  struct deos_router_dispatch_ctx prev = {0};
  bool had_prev = false;
  int slot = -1;

  k_spinlock_key_t key = k_spin_lock(&dispatch_ctx_lock);
  for (int i = 0; i < DEOS_ROUTER_MAX_DISPATCH_CTX; i++) {
    if (dispatch_ctx_table[i].in_use && dispatch_ctx_table[i].tid == tid) {
      slot = i;
      prev = dispatch_ctx_table[i];
      had_prev = true;
      break;
    }
    if (!dispatch_ctx_table[i].in_use && slot < 0) {
      slot = i;
    }
  }

  if (slot >= 0) {
    uint8_t copy_len = (msg->payload_len <= DEOS_MAX_PAYLOAD_LEN)
                           ? msg->payload_len
                           : DEOS_MAX_PAYLOAD_LEN;
    dispatch_ctx_table[slot].in_use = true;
    dispatch_ctx_table[slot].tid = tid;
    dispatch_ctx_table[slot].incoming_transport = incoming_transport;
    dispatch_ctx_table[slot].destination = msg->destination;
    dispatch_ctx_table[slot].service = msg->service;
    dispatch_ctx_table[slot].command = msg->command;
    dispatch_ctx_table[slot].payload_len = copy_len;
    if (copy_len > 0U) {
      memcpy(dispatch_ctx_table[slot].payload, msg->payload, copy_len);
    }
  }
  k_spin_unlock(&dispatch_ctx_lock, key);

  int rc = deos_dispatch_local(msg);

  if (slot >= 0) {
    key = k_spin_lock(&dispatch_ctx_lock);
    if (had_prev) {
      dispatch_ctx_table[slot] = prev;
    } else {
      dispatch_ctx_table[slot].in_use = false;
      dispatch_ctx_table[slot].tid = NULL;
    }
    k_spin_unlock(&dispatch_ctx_lock, key);
  }

  return rc;
}

deos_transport_t deos_router_get_current_incoming_transport(void) {
  struct deos_router_dispatch_ctx ctx;
  if (get_current_dispatch_ctx(&ctx)) {
    return ctx.incoming_transport;
  }
  return DEOS_TRANSPORT_LOCAL;
}

bool deos_router_in_external_broadcast_dispatch(void) {
  struct deos_router_dispatch_ctx ctx;
  if (get_current_dispatch_ctx(&ctx)) {
    return (ctx.incoming_transport != DEOS_TRANSPORT_LOCAL &&
            ctx.destination == DEOS_NODE_GLOBAL_BROADCAST);
  }
  return false;
}

static bool is_set_state_message(const deos_message_t *msg) {
  return (msg->service == DEOS_SERVICE_SYSTEM &&
          msg->command == DEOS_CMD_SYSTEM_SET_STATE &&
          (msg->message_class == DEOS_CLASS_COMMAND ||
           msg->message_class == DEOS_CLASS_REQUEST));
}

static void transmit_to_transport(deos_transport_t target,
                                  const deos_message_t *msg) {
  if (target >= DEOS_TRANSPORT_COUNT || transport_tx_registry[target] == NULL) {
    return;
  }
  int tx_rc = transport_tx_registry[target](msg);
  if (tx_rc == 0) {
    deos_net_stats_record_tx(target, (uint32_t)DEOS_UNIVERSAL_HEADER_SIZE + msg->payload_len);
  }
  /* Best-effort diagnostic mirror transport must never raise emergency TX faults */
  if (tx_rc != 0 && msg->priority == DEOS_PRIO_EMERGENCY && target != mirror_transport) {
    LOG_ERR("[ROUTER !! EMERGENCY TX FAILED] src=0x%02X dst=0x%02X trp=%s rc=%d",
            msg->source, msg->destination, deos_transport_name(target), tx_rc);
    deos_fault_raise(DEOS_FAULT_ROUTER_EMERGENCY_TX_FAILED, DEOS_FAULT_SEVERITY_ERROR);
  }
}

static void mirror_if_needed(const deos_message_t *msg,
                             deos_transport_t incoming_transport,
                             bool already_sent_to_mirror) {
  if (already_sent_to_mirror ||
      mirror_transport == DEOS_TRANSPORT_UNKNOWN ||
      mirror_transport == DEOS_TRANSPORT_LOCAL ||
      mirror_transport >= DEOS_TRANSPORT_COUNT ||
      incoming_transport == mirror_transport ||
      transport_tx_registry[mirror_transport] == NULL) {
    return;
  }
  if (transport_tx_registry[mirror_transport](msg) == 0) {
    deos_net_stats_record_tx(mirror_transport,
                             (uint32_t)DEOS_UNIVERSAL_HEADER_SIZE + msg->payload_len);
  }
}

void deos_router_set_lookup_fn(deos_router_lookup_fn_t lookup_fn) {
  app_route_lookup = lookup_fn;
  LOG_DBG("Routing policy lookup function set");
}

void deos_router_set_ingress_filter(deos_router_filter_fn_t filter_fn) {
  app_ingress_filter = filter_fn;
  LOG_DBG("Router ingress filter %s", filter_fn ? "enabled" : "cleared");
}

int deos_router_set_mirror_transport(deos_transport_t transport) {
  if (transport == DEOS_TRANSPORT_UNKNOWN) {
    mirror_transport = DEOS_TRANSPORT_UNKNOWN;
    LOG_DBG("Router traffic mirror disabled");
    return 0;
  }
  if (transport == DEOS_TRANSPORT_LOCAL || transport >= DEOS_TRANSPORT_COUNT) {
    return -EINVAL;
  }
  mirror_transport = transport;
  LOG_INF("Router traffic mirror enabled on %s", deos_transport_name(transport));
  return 0;
}

int deos_router_init(void) {
  for (int i = 0; i < DEOS_TRANSPORT_COUNT; i++) {
    transport_tx_registry[i] = NULL;
  }
  app_ingress_filter = NULL;
  mirror_transport = DEOS_TRANSPORT_UNKNOWN;
  k_spinlock_key_t key = k_spin_lock(&dispatch_ctx_lock);
  memset(dispatch_ctx_table, 0, sizeof(dispatch_ctx_table));
  k_spin_unlock(&dispatch_ctx_lock, key);
  LOG_INF("Router functionality initialized");
  return 0;
}

int deos_router_register_transport(deos_transport_t transport,
                                   deos_transport_tx_fn_t tx_fn) {
  if (transport >= DEOS_TRANSPORT_COUNT) {
    return -EINVAL;
  }
  transport_tx_registry[transport] = tx_fn;
  LOG_DBG("Registered TX callback for transport %s (%d)",
          deos_transport_name(transport), transport);
  return 0;
}

deos_transport_tx_fn_t deos_router_get_transport(deos_transport_t transport) {
  if (transport >= DEOS_TRANSPORT_COUNT) {
    return NULL;
  }
  return transport_tx_registry[transport];
}

void deos_route_message(const deos_message_t *msg,
                        deos_transport_t incoming_transport) {
  LOG_DBG("[ROUTER >> GELEN] %s (0x%02X) -> %s (0x%02X) | Hat: %s | Srv: %s | "
          "Cmd: %s (0x%02X) | Cls: %s | Seq: %u | Boyut: %d B",
          deos_node_name(msg->source), msg->source,
          deos_node_name(msg->destination), msg->destination,
          deos_transport_name(incoming_transport),
          deos_service_name(msg->service),
          deos_command_name(msg->service, msg->command), msg->command,
          deos_class_name(msg->message_class), msg->sequence, msg->payload_len);

  if (incoming_transport != DEOS_TRANSPORT_LOCAL && app_ingress_filter != NULL) {
    int filter_rc = app_ingress_filter(msg, incoming_transport);
    if (filter_rc != 0) {
      LOG_WRN("[ROUTER !! INGRESS DROP] %s (0x%02X) -> %s (0x%02X) | Hat: %s | "
              "Srv: %s | Cmd: %s (0x%02X) | Cls: %s | rc=%d",
              deos_node_name(msg->source), msg->source,
              deos_node_name(msg->destination), msg->destination,
              deos_transport_name(incoming_transport),
              deos_service_name(msg->service),
              deos_command_name(msg->service, msg->command), msg->command,
              deos_class_name(msg->message_class), filter_rc);
      return;
    }
  }

  if (msg->destination == DEOS_NODE_CAN_BROADCAST) {
    LOG_INF("[ROUTER -> CAN YAYIN] %s (0x%02X) -> CAN_BROADCAST (0xFE) | "
            "Hat: %s | Srv: %s | Cmd: %s (0x%02X) | Cls: %s | Seq: %u | "
            "Boyut: %d B",
            deos_node_name(msg->source), msg->source,
            deos_transport_name(incoming_transport),
            deos_service_name(msg->service),
            deos_command_name(msg->service, msg->command), msg->command,
            deos_class_name(msg->message_class), msg->sequence,
            msg->payload_len);
    int local_rc = dispatch_local_with_ctx(msg, incoming_transport);
    if (local_rc != 0 && incoming_transport != DEOS_TRANSPORT_LOCAL &&
        is_set_state_message(msg)) {
      LOG_WRN("[ROUTER !! ENGELLENDI] %s (0x%02X) -> CAN_BROADCAST | "
              "SET_STATE yerel dogrulamadan reddedildi (rc=%d), iletilmedi",
              deos_node_name(msg->source), msg->source, local_rc);
      return;
    }
    bool sent_to_mirror = false;
    if (incoming_transport != DEOS_TRANSPORT_CAN_FD) {
      transmit_to_transport(DEOS_TRANSPORT_CAN_FD, msg);
      if (DEOS_TRANSPORT_CAN_FD == mirror_transport) {
        sent_to_mirror = true;
      }
    }
    mirror_if_needed(msg, incoming_transport, sent_to_mirror);
    return;
  }

  if (!app_route_lookup) {
    LOG_WRN("[ROUTER !! DUSURULDU (DROP)] %s (0x%02X) -> %s (0x%02X) | Neden: "
            "Uygulama rota politikasi (c_routing_policy) tanimlamamis!",
            deos_node_name(msg->source), msg->source,
            deos_node_name(msg->destination), msg->destination);
    deos_net_stats_record_drop_no_route(incoming_transport);
    deos_fault_raise(DEOS_FAULT_ROUTER_NO_POLICY, DEOS_FAULT_SEVERITY_ERROR);
    return;
  }

  deos_transport_t target_transport = app_route_lookup(msg->destination);

  if (target_transport == DEOS_TRANSPORT_LOCAL) {
    LOG_INF("[ROUTER -> LOCAL] %s (0x%02X) -> %s (0x%02X) | Hat: %s | "
            "Srv: %s | Cmd: %s (0x%02X) | Cls: %s | Seq: %u | Boyut: %d B",
            deos_node_name(msg->source), msg->source,
            deos_node_name(msg->destination), msg->destination,
            deos_transport_name(incoming_transport),
            deos_service_name(msg->service),
            deos_command_name(msg->service, msg->command), msg->command,
            deos_class_name(msg->message_class), msg->sequence,
            msg->payload_len);
    mirror_if_needed(msg, incoming_transport, false);
    (void)dispatch_local_with_ctx(msg, incoming_transport);
    return;
  }

  if (target_transport == DEOS_TRANSPORT_BROADCAST_ALL) {
    /*
     * Split Horizon re-broadcast guard: if a local handler synchronously calls
     * deos_send(GLOBAL_BROADCAST, ...) while handling an external GLOBAL_BROADCAST
     * of the same (service, command), suppress the redundant echo so it neither
     * loops back onto the original ingress transport nor duplicates on other buses.
     * Distinct DEOS_PRIO_EMERGENCY escalations (e.g. CRITICAL FAULT) are never blocked.
     */
    if (incoming_transport == DEOS_TRANSPORT_LOCAL) {
      struct deos_router_dispatch_ctx active_ctx;
      if (get_current_dispatch_ctx(&active_ctx) &&
          active_ctx.incoming_transport != DEOS_TRANSPORT_LOCAL &&
          active_ctx.destination == DEOS_NODE_GLOBAL_BROADCAST) {
        bool same_cmd = (msg->service == active_ctx.service &&
                         msg->command == active_ctx.command);
        bool same_payload =
            (msg->payload_len == active_ctx.payload_len) &&
            (msg->payload_len == 0U ||
             memcmp(msg->payload, active_ctx.payload, msg->payload_len) == 0);
        bool is_distinct_emergency =
            (msg->priority == DEOS_PRIO_EMERGENCY) && !(same_cmd && same_payload);

        if (same_cmd && !is_distinct_emergency) {
          LOG_WRN("[ROUTER !! RE-BROADCAST BLOCKED] %s (0x%02X) -> GLOBAL_BROADCAST | "
                  "Srv: %s | Cmd: %s (0x%02X) | Active external broadcast from %s (Split Horizon)",
                  deos_node_name(msg->source), msg->source,
                  deos_service_name(msg->service),
                  deos_command_name(msg->service, msg->command), msg->command,
                  deos_transport_name(active_ctx.incoming_transport));
          deos_fault_raise(DEOS_FAULT_ROUTER_LOOPBACK_DETECTED, DEOS_FAULT_SEVERITY_WARNING);
          return;
        }
      }
    }

    LOG_INF("[ROUTER -> BROADCAST] %s (0x%02X) -> TUM DUGUMLER | Hat: %s | "
            "Srv: %s | Cmd: %s (0x%02X) | Cls: %s | Seq: %u | Boyut: %d B",
            deos_node_name(msg->source), msg->source,
            deos_transport_name(incoming_transport),
            deos_service_name(msg->service),
            deos_command_name(msg->service, msg->command), msg->command,
            deos_class_name(msg->message_class), msg->sequence,
            msg->payload_len);
    /* Run local handlers first; gate external SET_STATE broadcasts on local validation */
    int local_rc = dispatch_local_with_ctx(msg, incoming_transport);
    if (local_rc != 0 && incoming_transport != DEOS_TRANSPORT_LOCAL &&
        is_set_state_message(msg)) {
      LOG_WRN("[ROUTER !! ENGELLENDI] %s (0x%02X) -> GLOBAL_BROADCAST | "
              "SET_STATE yerel dogrulamadan reddedildi (rc=%d), diger hatlara iletilmedi",
              deos_node_name(msg->source), msg->source, local_rc);
      mirror_if_needed(msg, incoming_transport, false);
      return;
    }

    /* Route to all registered transports EXCEPT incoming */
    bool sent_to_mirror = false;
    for (int i = 1; i < DEOS_TRANSPORT_COUNT; i++) {
      deos_transport_t t = (deos_transport_t)i;
      if (t != incoming_transport && transport_tx_registry[t] != NULL) {
        transmit_to_transport(t, msg);
        if (t == mirror_transport) {
          sent_to_mirror = true;
        }
      }
    }
    mirror_if_needed(msg, incoming_transport, sent_to_mirror);
    return;
  }

  /* Enforce router-level authorization for externally forwarded unicast SET_STATE
   * (physical diagnostic USB_CDC transport has explicit developer exception) */
  if (incoming_transport != DEOS_TRANSPORT_LOCAL &&
      incoming_transport != DEOS_TRANSPORT_USB_CDC &&
      is_set_state_message(msg)) {
    const struct deos_config *cfg = deos_get_config();
    if (msg->payload_len != 1) {
      LOG_WRN("[ROUTER !! ENGELLENDI] %s (0x%02X) -> %s (0x%02X) | "
              "Gecersiz SET_STATE payload boyutu (%u)",
              deos_node_name(msg->source), msg->source,
              deos_node_name(msg->destination), msg->destination,
              msg->payload_len);
      return;
    }
    deos_state_t req_state = (deos_state_t)msg->payload[0];
    if (cfg && !deos_state_is_source_allowed(cfg->node_id, msg->source, req_state)) {
      LOG_WRN("[ROUTER !! ENGELLENDI] %s (0x%02X) -> %s (0x%02X) | "
              "Yetkisiz kaynak SET_STATE(%s) iletemez",
              deos_node_name(msg->source), msg->source,
              deos_node_name(msg->destination), msg->destination,
              deos_state_name(req_state));
      return;
    }
  }

  /* Prevent Loopback and check if transport is registered */
  if (target_transport != DEOS_TRANSPORT_UNKNOWN &&
      target_transport != incoming_transport &&
      target_transport < DEOS_TRANSPORT_COUNT &&
      transport_tx_registry[target_transport] != NULL) {

    LOG_INF("[ROUTER] %s (0x%02X) -> %s (0x%02X) | Hat: [%s -> %s] | Srv: %s | "
            "Cmd: %s (0x%02X) | Cls: %s | Seq: %u | Boyut: %d B",
            deos_node_name(msg->source), msg->source,
            deos_node_name(msg->destination), msg->destination,
            deos_transport_name(incoming_transport),
            deos_transport_name(target_transport),
            deos_service_name(msg->service),
            deos_command_name(msg->service, msg->command), msg->command,
            deos_class_name(msg->message_class), msg->sequence,
            msg->payload_len);
    transmit_to_transport(target_transport, msg);
    mirror_if_needed(msg, incoming_transport, (target_transport == mirror_transport));
  } else {
    if (target_transport == incoming_transport) {
      LOG_DBG(
          "[ROUTER(LOOPBACK)] src and dst: %s(0x%02X) | incoming transport: %s",
          deos_node_name(msg->destination), msg->destination,
          deos_transport_name(incoming_transport));
      /* Still mirror overheard same-bus traffic (e.g. CAN-to-CAN peer frames) */
      mirror_if_needed(msg, incoming_transport, false);
    } else {
      LOG_WRN("[ROUTER(DROP)] %s (0x%02X) -> %s (0x%02X) | Target Transport: "
              "%s (%d) | Cmd: %s (0x%02X)",
              deos_node_name(msg->source), msg->source,
              deos_node_name(msg->destination), msg->destination,
              deos_transport_name(target_transport), target_transport,
              deos_command_name(msg->service, msg->command), msg->command);
      mirror_if_needed(msg, incoming_transport, false);
      deos_net_stats_record_drop_no_route(incoming_transport);
      if (target_transport == DEOS_TRANSPORT_UNKNOWN || target_transport >= DEOS_TRANSPORT_COUNT) {
          deos_fault_raise(DEOS_FAULT_ROUTER_UNMAPPED_ROUTE, DEOS_FAULT_SEVERITY_WARNING);
      } else {
          deos_fault_raise(DEOS_FAULT_ROUTER_TRP_UNAVAILABLE, DEOS_FAULT_SEVERITY_WARNING);
      }
    }
  }
}
