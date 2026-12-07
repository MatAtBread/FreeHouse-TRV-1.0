#include "esp-now.hpp"

#include <sstream>
#include <string>

#include "esp_log.h"
#include "esp_wifi.h"
#include "string.h"

#include "encryption.h"
#include "../src/board.h"
#include "helpers.h"

#define PAIR_DELIM "\x1D"
#define MACSTR "%02X:%02X:%02X:%02X:%02X:%02X"
#define MAC2STR(mac) mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]
#define NOW_RESPONSE_TIME 20 // Was 50ms
#define PACK_VERSION 1       // PACK carries the hub's home channel and the RSSI it heard our JOIN at
// When re-pairing, only move away from the previous hub if another is better by this much. Small, since
// a manual unpair of a device on a marginally weaker hub should still be able to move it.
#define ROAM_MARGIN_DB 3

typedef uint8_t MACAddr[6];

const MACAddr BROADCAST_ADDR = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
RTC_DATA_ATTR static MACAddr hub = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
RTC_DATA_ATTR static MACAddr prevHub = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}; // The hub we were last unpaired from
RTC_DATA_ATTR static int wifiChannel = 0;
RTC_DATA_ATTR static signed int avgRssi = 0;

// Hack to debug the latest connection info
std::string debugNetworkInfo() {
  std::stringstream ss;
  char macStr[18];
  snprintf(macStr, sizeof(macStr), MACSTR, MAC2STR(hub));
  ss << "Hub: " << macStr << ", Channel: " << wifiChannel
     << ", Avg RSSI: " << avgRssi;
  return ss.str();
}

typedef struct {
  MACAddr mac;
  uint8_t channel; // The hub's home channel (v1 PACK), or the channel its strongest PACK was heard on (older hub)
  bool v1;         // The hub sent a v1 PACK
  int8_t bestRssi; // Strongest PACK heard on any channel. Score for older hubs, and v1 hubs with no on-channel samples
  uint8_t samples; // v1: number of PACKs heard on the hub's home channel, summed below
  int16_t downSum; // v1: sum of RSSI of those PACKs (hub -> TRV)
  int16_t upSum;   // v1: sum of RSSI the hub reported for the JOINs that elicited them (TRV -> hub)
} pairing_info_t;

static pairing_info_t pairInfo[20];
static pairing_info_t *volatile nextPair = NULL; // Non-NULL while collecting PACKs

// Called from the receive callback for each PACK while collecting.
// A hub is heard on adjacent channels too (2.4GHz channels overlap), so for v1 hubs only PACKs heard on the
// hub's home channel are scored: off-channel ones are attenuated, and their channel is wrong.
static void recordPack(const uint8_t *mac, const esp_wifi_rxctrl_t *rx, const uint8_t *data, int data_len) {
  pairing_info_t *const end = nextPair;
  if (end == NULL)
    return;

  uint8_t homeChannel = 0;
  int8_t upRssi = 0;
  if (data_len >= 7 && data[4] == PACK_VERSION && data[5] >= 1 && data[5] <= 14) {
    homeChannel = data[5];
    upRssi = (int8_t)data[6];
  }

  pairing_info_t *p = pairInfo;
  while (p < end && memcmp(p->mac, mac, sizeof(MACAddr)))
    p++;
  if (p == end) {
    if (end - pairInfo >= (int)(sizeof(pairInfo) / sizeof(pairing_info_t)))
      return; // Table full: ignore further hubs
    memset(p, 0, sizeof(*p));
    memcpy(p->mac, mac, sizeof(MACAddr));
    p->bestRssi = rx->rssi;
    p->channel = rx->channel;
    nextPair = end + 1;
  } else if (rx->rssi > p->bestRssi) {
    p->bestRssi = rx->rssi;
    if (!p->v1 && !homeChannel)
      p->channel = rx->channel;
  }

  if (homeChannel) {
    p->v1 = true;
    p->channel = homeChannel;
    if (rx->channel == homeChannel) {
      p->samples++;
      p->downSum += rx->rssi;
      p->upSum += upRssi;
    }
  }
}

// Higher is better. For v1 hubs, the weaker of the two directions, averaged over the on-channel samples.
static int hubScore(const pairing_info_t *p) {
  if (p->v1 && p->samples) {
    const int down = p->downSum / p->samples;
    const int up = p->upSum / p->samples;
    return down < up ? down : up;
  }
  return p->bestRssi;
}

esp_err_t add_peer(const uint8_t *mac, uint8_t channel) {
  esp_now_peer_info_t peer;
  memset(&peer, 0, sizeof(peer));
  memcpy(peer.peer_addr, mac, sizeof(peer.peer_addr));
  peer.channel = channel;
  peer.encrypt = false;

  return (esp_now_is_peer_exist(mac) ? esp_now_mod_peer
                                     : esp_now_add_peer)(&peer);
}

void EspNet::setTrv(Trv *t) {
  if (t == NULL) {
    ESP_LOGE(TAG, "setTrv: trv is NULL");
  }
  if (trv != NULL && trv != t) {
    ESP_LOGE(TAG, "sendStateToHub: trv is NOT NULL - re-entrant condition detected!");
  }
  trv = t;
}

void EspNet::sendStateToHub(Trv *t) {
  setTrv(t);
  wait(); // Ensure discovery is finished

  if (!bufferedMessage.empty()) {
    trv->processNetMessage(bufferedMessage.c_str());
    bufferedMessage.clear();
  }

  if (wifiChannel == 0 || memcmp(hub, BROADCAST_ADDR, sizeof(hub)) == 0) {
    ESP_LOGW(TAG, "Not paired with hub, not sending state");
    return;
  }

  add_peer(hub, wifiChannel);

  // TODO: Check if the state has changed since the last update
  const trv_state_t &state = trv->getState(); // causes a wait()
  auto json = trv->asJson(state, avgRssi);
  xEventGroupClearBits(sendEvent, BIT0);
  auto status = esp_now_send(hub, (uint8_t *)json.c_str(), json.length());
  if (status == ESP_OK) {
    if (!(xEventGroupWaitBits(sendEvent, BIT0, pdTRUE, pdTRUE, pdMS_TO_TICKS(100)) & BIT0))
      ESP_LOGW(TAG, "Send state [%u] %s Timed-out", json.length(), json.c_str());
    else
      ESP_LOGI(TAG, "Send state [%u] %s", json.length(), json.c_str());
  } else {
    ESP_LOGI(TAG, "Send state [%u] %s failed (%u)", json.length(), json.c_str(), status);
  }
}

void EspNet::data_receive_callback(const esp_now_recv_info_t *esp_now_info,
                                   const uint8_t *data, int data_len)
{
  avgRssi = avgRssi ? (avgRssi + esp_now_info->rx_ctrl->rssi) / 2
                    : esp_now_info->rx_ctrl->rssi;

  // JSON message received
  if (data[0] == '{')
  {
    // We got some data
    if (trv == NULL)
    {
      if (!bufferedMessage.empty())
      {
        ESP_LOGW(TAG, "recv-now: Overwriting buffered message: '%s'", bufferedMessage.c_str());
      }
      ESP_LOGI(TAG, "recv-now: Message received but trv is NULL (buffering)");
      bufferedMessage = std::string((const char *)data, data_len);
      return;
    }
    trv->processNetMessage((const char *)data);
    return;
  }

  // Pairing acknowledgement received
  if (memcmp(data, "PACK", 4) == 0)
  {
    if (nextPair == NULL)
    {
      ESP_LOGI(TAG, "Pairing finished!");
      return;
    }
    recordPack(esp_now_info->src_addr, esp_now_info->rx_ctrl, data, data_len);
    return;
  }

  if (memcmp(data, "JOIN", 4) == 0)
  {
    // We're not a hub/mesh. Just ignore this
    ESP_LOGI(TAG, "Ignore JOIN: src:" MACSTR " dst: " MACSTR ", ch %u+%u, rssi %d",
             MAC2STR(esp_now_info->src_addr), MAC2STR(esp_now_info->des_addr),
             esp_now_info->rx_ctrl->channel, esp_now_info->rx_ctrl->second,
             esp_now_info->rx_ctrl->rssi);
    return;
  }

  if (memcmp(data, "NACK", 4) == 0)
  {
    // Only our own hub can unpair us. While scanning, hub is the broadcast address, so this also ignores
    // stray NACKs that arrive mid-scan
    if (wifiChannel > 0 && memcmp(esp_now_info->src_addr, hub, sizeof(MACAddr)) == 0)
    {
      ESP_LOGW(TAG, "NACK from hub " MACSTR " on channel %d. Disconnecting",
               MAC2STR(esp_now_info->src_addr), esp_now_info->rx_ctrl->channel);
      unpair();
    } else {
      ESP_LOGI(TAG, "Ignore NACK from " MACSTR " (not our hub)", MAC2STR(esp_now_info->src_addr));
    }
    return;
  }

  // Other unknown message received
  ESP_LOGI(TAG, "?recv-now: src:" MACSTR " dst: " MACSTR ", ch %u+%u, rssi %d: %.*s",
           MAC2STR(esp_now_info->src_addr), MAC2STR(esp_now_info->des_addr),
           esp_now_info->rx_ctrl->channel, esp_now_info->rx_ctrl->second,
           esp_now_info->rx_ctrl->rssi, data_len, data);
  return;
}

void EspNet::data_send_callback(const uint8_t *mac_addr,
                                esp_now_send_status_t status) {
  if (sendEvent)
    xEventGroupSetBits(sendEvent, BIT0);
  if (status != ESP_NOW_SEND_SUCCESS) {
    if (memcmp(hub, mac_addr, sizeof(hub)) == 0) {
      ESP_LOGI(TAG, "send-now: " MACSTR " %s (hub )" MACSTR " %s)", MAC2STR(mac_addr), MAC2STR(hub), "failed - disconnecting");
      unpair();
    } else {
      // This can happen if we get a NACK from a hub we tried to contact, or we moved hubs
      ESP_LOGI(TAG, "send-now: " MACSTR " %s (hub )" MACSTR " %s)", MAC2STR(mac_addr), MAC2STR(hub), "failed - not hub");
    }
  } else {
    ESP_LOGI(TAG, "send-now: " MACSTR " %s", MAC2STR(mac_addr), "ok");
  }
}

EspNet *instance;
static void boundRx(const esp_now_recv_info_t *esp_now_info,
                    const uint8_t *data, int data_len) {
  if (instance)
    instance->data_receive_callback(esp_now_info, data, data_len);
}
static void boundTx(const esp_now_send_info_t *tx_info,
                    esp_now_send_status_t status) {
  if (instance)
    instance->data_send_callback(tx_info->des_addr, status);
}

EspNet::EspNet() : trv(NULL) {
  ESP_LOGI(TAG, "Init EspNet");
  instance = this;
  sendEvent = xEventGroupCreate();
  StartTask(EspNet);
}

void EspNet::deinit() {
  ESP_LOGI(TAG, "De-init radio");
  ESP_ERROR_CHECK(esp_now_deinit());
  ESP_ERROR_CHECK(esp_wifi_stop());
  ESP_ERROR_CHECK(dev_wifi_deinit());
}

EspNet::~EspNet() {
  instance = NULL;
  if (this->joinPhrase)
    free(this->joinPhrase);
  if (sendEvent)
    vEventGroupDelete(sendEvent);

  // Skip slow radio de-init before sleep; hardware power-down handles it faster.
  // deinit();
}

static volatile uint8_t new_channel = 0xFF; // Invalid channel
static void channel_change_event(void *event_handler_arg,
                                 esp_event_base_t event_base, int32_t event_id,
                                 void *event_data) {
  // ESP_LOGI(TAG, "Channel change event %s %ld", event_base, event_id);
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_HOME_CHANNEL_CHANGE) {
    wifi_event_home_channel_change_t *event =
        (wifi_event_home_channel_change_t *)event_data;
    // ESP_LOGI(TAG, "Channel change %u+%u was %u+%u", event->new_chan,
    // event->new_snd, event->old_chan, event->old_snd);
    new_channel = event->new_chan;
  }
}

esp_err_t set_channel(uint8_t channel) {
  uint8_t current;
  wifi_second_chan_t secondary;
  esp_err_t e = esp_wifi_get_channel(&current, &secondary);
  ESP_LOGI(TAG, "Set wifi channel %d, current = %d", channel, current);
  if (e == ESP_OK && current == channel) {
    return ESP_OK;
  }
  new_channel = 0xFF; // Reset volatile
  e = esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
  if (e == ESP_OK) {
    int elapsed = 0;
    while (new_channel != channel && elapsed < 500) {
      delay(5);
      elapsed += 5;
    }
    if (new_channel != channel) {
      ESP_LOGW(TAG, "Timed out waiting for channel %d change event", channel);
      e = ESP_ERR_TIMEOUT;
    } else {
      wifiChannel = channel;
    }
  } else {
    ESP_LOGE(TAG, "Failed to set channel %d", channel);
  }
  return e;
}

void EspNet::pair_with_hub() {
  esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_HOME_CHANNEL_CHANGE,
                             channel_change_event, NULL);

  add_peer(BROADCAST_ADDR, 0);
  memset(pairInfo, 0, sizeof(pairInfo));
  nextPair = pairInfo;

  wifi_country_t country = {.cc = "GB",
                            .schan = 1,
                            .nchan = 13,
                            .policy = WIFI_COUNTRY_POLICY_MANUAL};

  ESP_LOGI(TAG, "Wifi channel info %3s %d %d policy %d", country.cc,
           country.schan, country.nchan, country.policy);

  for (uint8_t ch = country.schan; ch < country.schan + country.nchan; ch++) {
    set_channel(ch);
    esp_now_send(BROADCAST_ADDR, this->joinPhrase, this->joinPhraseLen);
    delay(NOW_RESPONSE_TIME); // Wait for responses
  }

  // If there's a choice to make, take a second sample on each candidate's home channel: a single
  // packet's RSSI varies by several dB from one to the next
  if (nextPair - pairInfo > 1) {
    bool sampled[15] = {false};
    for (auto p = pairInfo; p < nextPair; p++) {
      const uint8_t ch = p->channel;
      if (ch < sizeof(sampled) && !sampled[ch]) {
        sampled[ch] = true;
        set_channel(ch);
        esp_now_send(BROADCAST_ADDR, this->joinPhrase, this->joinPhraseLen);
        delay(NOW_RESPONSE_TIME);
      }
    }
  }

  pairing_info_t *lastPair = nextPair;
  nextPair = NULL;

  pairing_info_t *best = NULL;
  pairing_info_t *prev = NULL;
  for (auto p = pairInfo; p < lastPair; p++) {
    add_peer(p->mac, p->channel);
    if (!best || hubScore(p) > hubScore(best))
      best = p;
    if (memcmp(p->mac, prevHub, sizeof(MACAddr)) == 0)
      prev = p;
  }
  if (debugFlag(DEBUG_LOG_INFO)) {
    for (auto p = pairInfo; p < lastPair; p++) {
      ESP_LOGI(TAG, "Hub " MACSTR " ch %u%s: down %d up %d (%u samples), best %d, score %d%s",
               MAC2STR(p->mac), p->channel, p->v1 ? "" : " (old hub)",
               p->samples ? p->downSum / p->samples : 0,
               p->samples ? p->upSum / p->samples : 0, p->samples,
               p->bestRssi, hubScore(p), p == prev ? " (previous)" : "");
    }
  }
  // Prefer the hub we were on unless another is clearly better: re-pairing after a spurious disconnect is
  // common, and this stops devices that are equidistant between hubs from flapping
  if (prev && best != prev && hubScore(best) < hubScore(prev) + ROAM_MARGIN_DB) {
    ESP_LOGI(TAG, "Staying with previous hub (score %d vs %d)", hubScore(prev), hubScore(best));
    best = prev;
  }

  if (best == NULL) {
    ESP_LOGW(TAG, "Failed to find hub");
  } else {
    for (auto p = pairInfo; p < lastPair; p++) {
      if (p != best) {
        add_peer(p->mac, p->channel);
        set_channel(p->channel);
        // Wait for the NACK to go before changing channel, or it may be lost and the hub keeps a stale pairing
        xEventGroupClearBits(sendEvent, BIT0);
        if (ERR_BACKTRACE(esp_now_send(p->mac, (const uint8_t *)"NACK", 5)) == ESP_OK)
          xEventGroupWaitBits(sendEvent, BIT0, pdTRUE, pdTRUE, pdMS_TO_TICKS(NOW_RESPONSE_TIME));
        ESP_LOGI(TAG, "Nack'd hub " MACSTR " channel %d, score %d",
                 MAC2STR(p->mac), p->channel, hubScore(p));
      }
    }

    memcpy(hub, best->mac, sizeof(MACAddr));
    set_channel(best->channel);
    ESP_LOGI(TAG, "Paired with hub " MACSTR " on channel %d, score %d", MAC2STR(hub),
             wifiChannel, hubScore(best));
  }
  esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_HOME_CHANNEL_CHANGE,
                               channel_change_event);
}

void EspNet::unpair() {
  ESP_LOGI(TAG, "Unpairing from hub " MACSTR, MAC2STR(hub));
  if (memcmp(hub, BROADCAST_ADDR, sizeof(hub)) != 0)
    memcpy(prevHub, hub, sizeof(prevHub));
  memcpy(hub, BROADCAST_ADDR, sizeof(hub));
  wifiChannel = 0;
}

typedef struct {
  size_t len;
  uint8_t phrase[512];
  char deviceName[32];
  uint8_t passKey[32];
} join_cache_t;

RTC_DATA_ATTR static join_cache_t prevJoin;

void EspNet::task() {
  uint8_t *out;
  size_t out_len;

  const char* currentName = Trv::deviceName();
  const uint8_t* currentKey = Trv::getPassKey();

  // Validate cache against current identity
  bool cacheValid = (esp_reset_reason() == ESP_RST_DEEPSLEEP) &&
                    (prevJoin.len > 0) &&
                    (prevJoin.len <= sizeof(prevJoin.phrase)) &&
                    (strcmp(prevJoin.deviceName, currentName) == 0) &&
                    (memcmp(prevJoin.passKey, currentKey, 32) == 0);

  if (cacheValid) {
    this->joinPhrase = (uint8_t *)malloc(prevJoin.len);
    memcpy(this->joinPhrase, prevJoin.phrase, prevJoin.len);
    this->joinPhraseLen = prevJoin.len;
    ESP_LOGI(TAG, "Using cached JOIN phrase (%d bytes)", (int)this->joinPhraseLen);
  } else {
    std::stringstream pairName;
    pairName << currentName
             << PAIR_DELIM "FreeHouse" PAIR_DELIM "{"
                           "\"model\":\"" FREEHOUSE_MODEL "\","
                           "\"state_version\":"
             << Trv::stateVersion()
             << ","
                "\"build\":\""
             << versionDetail
             << "\","
                "\"writeable\":[";

    for (auto p = Trv::writeable; *p; p++) {
      if (p != Trv::writeable)
        pairName << ",";
      pairName << "\"" << *p << "\"";
    }
    pairName << "]}";

    ESP_LOGI(TAG, "Pairing as: %s", pairName.str().c_str());
    if (encrypt_bytes_with_passphrase(pairName.str().c_str(), 0,
                                      currentKey, &out,
                                      &out_len) == 0) {
      this->joinPhraseLen = out_len + 4;
      this->joinPhrase = (uint8_t *)malloc(this->joinPhraseLen);
      *((uint32_t *)this->joinPhrase) = *((const uint32_t *)"JOIN");
      memcpy(this->joinPhrase + 4, out, out_len);
      free(out);

      // Update RTC cache for future wakes
      if (this->joinPhraseLen <= sizeof(prevJoin.phrase)) {
        prevJoin.len = this->joinPhraseLen;
        memcpy(prevJoin.phrase, this->joinPhrase, prevJoin.len);
        strncpy(prevJoin.deviceName, currentName, sizeof(prevJoin.deviceName)-1);
        memcpy(prevJoin.passKey, currentKey, 32);
      }
    } else {
      prevJoin.len = 0;
      ESP_LOGW(TAG, "Failed to encrypt JOIN");
    }
  }

  // 2. Configure WiFi (formerly in constructor)
  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(dev_wifi_init(&cfg));

  // 3. Avoid NVS usage for faster startup
  ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

  // 4. Set minimal WiFi mode (STA or AP)
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_start());

  // 5. Initialize ESP-NOW
  ESP_ERROR_CHECK(esp_now_init());

  // 7. Register callbacks
  esp_now_register_recv_cb(boundRx);
  esp_now_register_send_cb(boundTx);
  ESP_LOGI(TAG, "EspNet created");

  for (int retries = 0; retries < 2; retries++) {
    // If we have a channel but no hub address, we aren't really paired
    if (memcmp(hub, BROADCAST_ADDR, sizeof(hub)) == 0) {
      wifiChannel = 0;
    }

    if (wifiChannel == 0) {
      this->pair_with_hub();
    } else {
      ESP_LOGI(TAG, "Already paired with hub " MACSTR, MAC2STR(hub));
      esp_wifi_set_channel(wifiChannel, WIFI_SECOND_CHAN_NONE);
      // We send a PAIR here just to elicit any deferred messages
      add_peer(hub, wifiChannel);
      esp_now_send(hub, this->joinPhrase, this->joinPhraseLen);
    }
    delay(NOW_RESPONSE_TIME); // Wait for responses
    // If we were disconnected from the hub, try again (once)
    if (!(wifiChannel == 0 || memcmp(hub, BROADCAST_ADDR, sizeof(hub)) == 0)) {
      break;
    }
  }
}

void EspNet::checkMessages(Trv *t) {
  // Wait for the background discovery/ping to complete
  wait();

  setTrv(t);

  if (!bufferedMessage.empty()) {
    trv->processNetMessage(bufferedMessage.c_str()); // Will trv->wait() if necessary
    bufferedMessage.clear();
  }

  // If discovery hasn't settled on a hub, the task will yield.
  // We can add logic here if we need to do more after trv is available.
}

