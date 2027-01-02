// SPDX-License-Identifier: BSD-2-Clause-Patent
// The WiFi module's network side: the Ethernet interface the system routes through, the registry entries by which the wireless daemon and
// the network configuration find a wireless interface, and the Apple80211 requests (ioctls on that interface) the daemon uses to scan,
// join and read state. Nothing here talks to the radio: it calls the module's station interface (nw_abi.h) and turns what it answers into
// the structures the system's wireless framework reads.
//
// Layouts below are those the framework reads and writes; where a field's meaning is not known it is left zero. Every request is written
// to the log (type, direction, length) and a request that is not handled is refused, so which ones the framework needs shows in the log.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOUserClient.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <mach/kmod.h>
#include <sys/kern_event.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_media.h>
#include <net/if_ether.h>
#include <net/kpi_interface.h>
extern "C" {
#include <net/bpf.h>
}
#include <net/if_types.h>
#include <netinet/in.h>
#include <sys/kpi_mbuf.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <sys/systm.h>
extern "C" {
int proc_selfpid(void);
void proc_name(int pid, char *buf, int size);
int peridot_wifi_persist_save(const void *buf, size_t len);
int peridot_wifi_persist_load(void *buf, size_t cap, size_t *outLen);
int peridot_wifi_persist_clear(void);
}
#include <stdarg.h>
#include "nw_abi.h"
#include "nw_control_endpoint.h"
#include "WifiScan.h"
#include "WifiScanResult.h"
#include "WifiScanPolicy.h"
static_assert(SHENG_WIFI_SCAN_FREQUENCIES == NW_WIFI_SCAN_FREQUENCIES_MAX, "the frequencies a scan request carries");

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
// macOS: en0 is ShengEthernet (an IOEthernetController of the original IONetworkingFamily, ShengEthernet.cpp), which carries this
// module's frames; the family's PeridotNetworkInterface, PeridotNetworkStack and IO80211 classes exist there, so none is defined here, and no
// ifnet of its own is made. The interface's ifnet exists once the network configuration has named it.
#define SHENG_WIFI_ETHERNET 1
extern "C" bool sheng_ethernet_wifi_attach(int (*output)(mbuf_t), int (*request)(unsigned long, void *),
                                           int (*kernelRequest)(unsigned long, void *, void *, uint32_t));
extern "C" void sheng_ethernet_wifi_link(bool up);
extern "C" ifnet_t sheng_ethernet_ifnet(void);
extern "C" unsigned sheng_receive_ethernet_batch(mbuf_t packets);
extern "C" void sheng_wifi_resume_output(void);
#else
#define SHENG_WIFI_ETHERNET 0
extern kmod_info_t g_kernel_kmod_info;
extern "C" void wifi_net_static_init(void) __asm__("__GLOBAL__sub_I_WifiNet.cpp");
#endif
extern "C" void native_wifi_logf(int level, const char *fmt, ...);
extern "C" int sheng_wifi_file(const char *name, const uint8_t **data, size_t *size);
extern "C" void sheng_wifi_wake(void);   // WifiProbe.cpp: the WiFi thread sends the queued frame now

#define SIOCSA80211 0x802869c8UL   // _IOW('i', 200, struct apple80211req)
#define SIOCGA80211 0xc02869c9UL   // _IOWR('i', 201, struct apple80211req)

// (the header declares it without C linkage; the symbol is the C one)
extern "C" int sheng_kev_post(struct kev_msg *) __asm__("_kev_post_msg");
extern "C" int boot_kthread_report(const char *name, char *out, unsigned size);   // BootUiTraceProbe.c
extern "C" unsigned boot_cpu_kick(char *out, unsigned size);                      // BootUiTraceProbe.c

namespace {

struct apple80211req {
  char req_if_name[16];
  int32_t req_type;
  int32_t req_val;
  uint32_t req_len;
  uint32_t req_kernel;   // the layout's padding: nonzero when req_data is a kernel buffer (a user client's request); an ioctl clears it
  user_addr_t req_data;
};
static_assert(sizeof(apple80211req) == 40 && __builtin_offsetof(apple80211req, req_data) == 32, "request layout");

// request types
enum {
  kSsid = 1, kAuthType = 2, kCipherKey = 3, kChannel = 4, kPowerSave = 5, kTxPower = 7, kRate = 8, kBssid = 9, kScanReq = 10, kScanResult = 11,
  kCardCaps = 12, kState = 13, kPhyMode = 14, kOpMode = 15, kRssi = 16, kNoise = 17, kPower = 19, kAssociate = 20, kAssociateResult = 21,
  kDisassociate = 22, kSupportedChannels = 27, kLocale = 28, kDeauth = 29, kDriverVersion = 43, kHardwareVersion = 44, kCountryCode = 51,
  kRadioInfo = 54, kScanReqMultiple = 86, kScanCacheClear = 90, kCurrentNetwork = 103, kRssiBounds = 106, kChannelsInfo = 207, kHwSupportedChannels = 254,
  kAbortScan = 382, kVirtualIfState = 503, kEventFilter = 564,
};
// The scan request's type field (offset 0x34): 3 asks for the results already held; the framework reads them at once, without waiting
// for the scan-done event.
enum { kScanTypeCached = 3 };
// events
enum { kEvPowerChanged = 1, kEvSsidChanged = 2, kEvBssidChanged = 3, kEvLinkChanged = 4, kEvAssocDone = 9, kEvScanDone = 10, kEvRssiChanged = 39 };
// results of an association, as the framework numbers them
enum { kAssocPending = 0, kAssocOk = 1, kAssocFailed = 2, kAssocTimeout = 9, kAssocBadKey = 21 };

// 24A446 _dispatchAsyncAssocEvent reads ten 52-byte AP records followed by
// result at 0x214 and its validity flag at 0x218. An empty event is unsafe.
struct assoc_event27 {
  uint8_t attempts[10][52];
  uint32_t reserved[2], reason, result, has_result;
};
static_assert(sizeof(assoc_event27) == 540 && __builtin_offsetof(assoc_event27, result) == 0x214 &&
              __builtin_offsetof(assoc_event27, has_result) == 0x218, "24A446 association event");

using channel = sheng_wifi_channel;
struct channels_list { uint32_t version, count; channel list[401]; uint32_t unused; };           // 4824 bytes
using scan_result = sheng_wifi_scan_result;                                                       // 0x8e8 bytes (WifiScanResult.h)
struct assoc_parameters {
  uint32_t ssid_length; uint8_t ssid[32]; uint8_t bssid[6], unused[2];
  uint32_t key_version, key_length, key_cipher; uint16_t key_flags, key_index; uint8_t key[64];
};
struct assoc_request {                                                                            // legacy: 592 bytes
  uint32_t version; uint16_t mode, auth_lower, auth_upper, unused;
  assoc_parameters network; uint8_t rest[0x250 - 0x88];
};
// 24A446 IO80211 __performAssociation uses 32-bit authentication fields. The network
// prefix moves by four bytes; the trailing fields also grow. Both requests use version 1.
struct assoc_request27 {                                                                          // 656 bytes
  uint32_t version; uint16_t mode, unused; uint32_t auth_lower, auth_upper;
  assoc_parameters network; uint8_t rest[0x290 - 0x8c];
};
struct link_event { uint8_t down, unused0[3]; int32_t rssi; uint16_t snr, noise; uint8_t unused1[4]; uint8_t involuntary, unused2[3]; uint32_t reason, subreason; uint8_t unused3[4]; };
static_assert(sizeof(scan_result) == SHENG_WIFI_SCAN_RESULT_BYTES && __builtin_offsetof(scan_result, ssid_length) == 0x60 &&
              __builtin_offsetof(scan_result, age_ms) == 0x84 && __builtin_offsetof(scan_result, elements) == SHENG_WIFI_SCAN_ELEMENTS &&
              __builtin_offsetof(scan_result, timestamp) == SHENG_WIFI_SCAN_TIMESTAMP, "scan result layout");
static_assert(sizeof(assoc_parameters) == 0x7c && __builtin_offsetof(assoc_parameters, key) == 0x3c &&
              __builtin_offsetof(assoc_parameters, key_length) == 0x30 &&
              __builtin_offsetof(assoc_parameters, key_cipher) == 0x34, "association network prefix");
static_assert(sizeof(assoc_request) == 592 && __builtin_offsetof(assoc_request, network) == 0x0c, "legacy association layout");
static_assert(sizeof(assoc_request27) == 656 && __builtin_offsetof(assoc_request27, network) == 0x10, "24A446 association layout");
static_assert(sizeof(channels_list) == 4824, "channel list layout");
static_assert(sizeof(link_event) == 32, "link event layout");
// PERIDOT_F453_RSSI_EVENT: 24A446 IO80211 event 39 (APPLE80211_M_RSSI_CHANGED, 0x2867bcd64)
// requires payload size >= 0x250 (592 bytes); optional sections are byte-flag gated.
struct rssi_event27 {
  uint8_t has_rssi;          // 0x00
  uint8_t pad0[3];           // 0x01..0x03
  int32_t rssi;              // 0x04 -> "RSSI" (kCFNumberSInt32Type)
  uint8_t has_per_core_rssi; // 0x08
  int8_t  core0_rssi;        // 0x09 -> "RSSI_PER_CORE"[0] (kCFNumberSInt8Type, != 0x80)
  int8_t  core1_rssi;        // 0x0a -> "RSSI_PER_CORE"[1] (kCFNumberSInt8Type, != 0x80)
  uint8_t has_snr;           // 0x0b
  int16_t snr;               // 0x0c -> "SNR" (kCFNumberSInt16Type)
  uint8_t has_noise;         // 0x0e
  uint8_t pad1;              // 0x0f
  int16_t noise;             // 0x10 -> "NOISE" (kCFNumberSInt16Type)
  uint8_t rest[0x250 - 0x12];
};
static_assert(sizeof(rssi_event27) == 0x250 &&
              __builtin_offsetof(rssi_event27, rssi) == 0x04 &&
              __builtin_offsetof(rssi_event27, has_per_core_rssi) == 0x08 &&
              __builtin_offsetof(rssi_event27, core0_rssi) == 0x09 &&
              __builtin_offsetof(rssi_event27, core1_rssi) == 0x0a &&
              __builtin_offsetof(rssi_event27, has_snr) == 0x0b &&
              __builtin_offsetof(rssi_event27, snr) == 0x0c &&
              __builtin_offsetof(rssi_event27, has_noise) == 0x0e &&
              __builtin_offsetof(rssi_event27, noise) == 0x10,
              "24A446 RSSI event layout");

ifnet_t gIf;
uint8_t gMac[6];
lck_grp_t *gGrp;
lck_mtx_t *gLock;
bool gPower = true;
bool gLinkSuppressed;   // hide the old station snapshot while an explicit disconnect drains
bool gKeepJoin;         // wifi-aj=2: the unattended test join owns the association; the wireless daemon's disconnects are not carried out
bool gKeyed;   // the last join used a passphrase
uint32_t gAuthUpper;   // PERIDOT_F208_WPA3_SAE: upper auth bits from last join
uint32_t gRxFrames, gRxErrors; int gRxLastError;
uint32_t gRxNoBuffer, gRxChains, gRxLongest;   // frames dropped for want of a buffer, frames that took a chain, the longest frame
mbuf_t gRxHead, gRxTail;
mbuf_t gRxSpare;         // spare packets of the batch being received (WiFi thread only)
mbuf_t gRxSpareParked;   // the same list between two batches: the next batch takes it back, the traffic thread frees it once receive is quiet
uint32_t gRxBulkAllocations, gRxAllocRetries;
uint32_t gRxPendingPackets, gRxPendingBytes, gRxBatches, gRxLargestBatch;
uint32_t gRxBatchSizes[7];   // batches of 1, 2-3, 4-7, 8-15, 16-31, 32-63 and 64 frames
uint32_t gTxRefused;         // frames the module's transmit queue did not take
// log-wifi=1: the time each stage of a received frame takes on the WiFi thread (mach time units) and the order of TCP segments.
bool gRxProfile;
struct { uint64_t alloc, copy, input; } gRxTime;
struct { unsigned count, kicks, cleared, longest; bool kicked; } gStall;   // input thread stalls (check_input)   // frames handed to the stack, refused ones and the last refusal
int gAssocResult = kAssocPending;
bool gAssocModern;
bool gJoinPending;
unsigned gScanCursor, gScanning;
// When the channels were last scanned on the air and since when the link is up (WifiScanPolicy.h), in ms of the clock that counts sleep.
sheng_wifi_air gAir;
uint64_t gLinkUpMs;
uint64_t continuous_ms() { uint64_t ns = 0; absolutetime_to_nanoseconds(mach_continuous_time(), &ns); return ns / 1000000; }
bool gUserJoin;  // the wireless daemon joined, left or switched the radio itself: the unattended test join steps aside
uint32_t gLogged[256 / 32];

// PERIDOT_F228_WIFI_PERSIST: Kernel-persisted auto-reconnect profile (OwnerData /private/var/ngpu/wifi-autoconnect.dat).
// Coexists with native wifid/Keychain auto-join: waits for wifid first, auto-joins if wifid does not,
// protects the auto-join against wifid's boot-time unknown-network disassoc, while ALWAYS honoring
// user Wi-Fi OFF (kPower 0) and Settings network switch (kAssociate).
struct WifiPersistRecord {
  uint32_t magic;       // 0x57494649u ('WIFI')
  uint32_t version;     // 1u
  uint8_t  ssid_len;    // 1..32
  uint8_t  key_len;     // 0 or 8..64
  uint8_t  keyed;       // 0 or 1
  uint8_t  reserved;
  uint32_t auth_upper;  // 0, 0x10 (WPA2), or 0x1000 (WPA3-SAE)
  uint8_t  ssid[32];
  char     key[64];
  uint32_t checksum;
  uint32_t freq_mhz;    // PERIDOT_F229_SCAN_DONE: last connected channel MHz for fast single-channel boot scan
  uint32_t pad[2];
};
static_assert(sizeof(WifiPersistRecord) == 128, "WifiPersistRecord must be 128 bytes");
static constexpr uint32_t kWifiPersistMagic = 0x57494649u;
static constexpr uint32_t kWifiPersistVer   = 1u;

uint32_t wifi_persist_checksum(const WifiPersistRecord &r) {
  const uint8_t *p = reinterpret_cast<const uint8_t *>(&r);
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < 112; ++i) { h ^= p[i]; h *= 16777619u; }
  return h;
}
bool wifi_persist_valid(const WifiPersistRecord &r) {
  if (r.magic != kWifiPersistMagic || r.version != kWifiPersistVer) return false;
  if (r.ssid_len == 0 || r.ssid_len > 32) return false;
  if (r.keyed) {
    if (r.key_len < 8 || r.key_len > 64) return false;
  } else {
    if (r.key_len != 0) return false;
  }
  return r.checksum == wifi_persist_checksum(r);
}

bool gPersistEnabled = true;
bool gAutoJoined = false;
bool gAutoJoinInFlight = false;
bool gUserDisabledRadio = false;
bool gUserExplicitLeave = false;
bool gPendingCredValid = false;
bool gCachedCredValid = false;
WifiPersistRecord gPendingCred{};
WifiPersistRecord gSaveCred{};
WifiPersistRecord gCachedCred{};
volatile uint32_t gPersistOp = 0; // 0=idle, 1=save
uint32_t gPersistSaves = 0;
uint32_t gPersistAttempts = 0;
uint32_t gPersistOk = 0;
uint32_t gPersistIgnDisassoc = 0;
uint32_t gPersistLastRc = 0;
uint64_t gPersistLinkLostMs = 0;

// PERIDOT_F335_WIFI_MULTI_PERSIST: Multi-profile (up to 16) MRU persisted Wi-Fi table
// in /private/var/ngpu/wifi-autoconnect.dat, with seamless migration from legacy 128B v1 file.
// Heap-allocated via IOMallocData so native __DATA/__bss never grows past its segment boundary.
static constexpr uint32_t kWifiPersistV2Magic = 0x57494632u; // 'WIF2'
static constexpr uint32_t kWifiPersistV2Ver   = 2u;
static constexpr uint32_t kMaxWifiProfiles    = 16u;

struct WifiPersistTableV2 {
  uint32_t magic;
  uint32_t version;
  uint32_t count;      // 0..kMaxWifiProfiles
  uint32_t checksum;
  WifiPersistRecord entries[kMaxWifiProfiles];
};
static_assert(sizeof(WifiPersistTableV2) == 16 + 16 * 128, "WifiPersistTableV2 must be 2064 bytes");

struct WifiPersistMultiState {
  WifiPersistTableV2 saved;
  WifiPersistTableV2 io; // owned exclusively by persistWifiThread
  uint64_t retryAfterMs[kMaxWifiProfiles];
  uint32_t consecFails[kMaxWifiProfiles];
  uint64_t joiningSinceMs;      // owned by persistWifiThread
  uint64_t lastLinkLostSeenMs;  // owned by persistWifiThread
  uint32_t lastUpSlotPlus1;     // 1..count of most recently connected profile (under gLock)
  uint32_t staleClearCount;     // owned by persistWifiThread
  uint64_t userPauseUntilMs;    // pause background auto-join briefly after a failed manual join (under gLock)
};

WifiPersistMultiState *gMultiPersist = nullptr;
uint32_t gAutoJoinSlotPlus1 = 0; // 0 = none, 1..kMaxWifiProfiles = slot index + 1

uint32_t wifi_persist_table_checksum(const WifiPersistTableV2 &t) {
  const uint8_t *hdr = reinterpret_cast<const uint8_t *>(&t);
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < 12; ++i) { h ^= hdr[i]; h *= 16777619u; }
  uint32_t cnt = t.count <= kMaxWifiProfiles ? t.count : kMaxWifiProfiles;
  const uint8_t *eb = reinterpret_cast<const uint8_t *>(t.entries);
  const size_t nbytes = static_cast<size_t>(cnt) * sizeof(WifiPersistRecord);
  for (size_t i = 0; i < nbytes; ++i) { h ^= eb[i]; h *= 16777619u; }
  return h;
}

bool wifi_persist_table_valid(const WifiPersistTableV2 &t, size_t gotLen) {
  if (gotLen < 16u || t.magic != kWifiPersistV2Magic || t.version != kWifiPersistV2Ver) return false;
  if (t.count == 0u || t.count > kMaxWifiProfiles) return false;
  if (gotLen < 16u + static_cast<size_t>(t.count) * sizeof(WifiPersistRecord)) return false;
  if (t.checksum != wifi_persist_table_checksum(t)) return false;
  for (uint32_t i = 0; i < t.count; ++i) {
    if (!wifi_persist_valid(t.entries[i])) return false;
  }
  return true;
}

void wifi_persist_upsert_locked(WifiPersistMultiState *ms, const WifiPersistRecord &rec) {
  if (!ms) return;
  uint32_t cnt = ms->saved.count <= kMaxWifiProfiles ? ms->saved.count : kMaxWifiProfiles;
  uint32_t found = cnt;
  for (uint32_t i = 0; i < cnt; ++i) {
    if (ms->saved.entries[i].ssid_len == rec.ssid_len &&
        !memcmp(ms->saved.entries[i].ssid, rec.ssid, rec.ssid_len)) {
      found = i;
      break;
    }
  }
  if (found < cnt) {
    for (uint32_t i = found; i > 0u; --i) {
      ms->saved.entries[i] = ms->saved.entries[i - 1u];
      ms->retryAfterMs[i] = ms->retryAfterMs[i - 1u];
      ms->consecFails[i] = ms->consecFails[i - 1u];
    }
  } else {
    uint32_t moveCnt = (cnt < kMaxWifiProfiles) ? cnt : (kMaxWifiProfiles - 1u);
    for (uint32_t i = moveCnt; i > 0u; --i) {
      ms->saved.entries[i] = ms->saved.entries[i - 1u];
      ms->retryAfterMs[i] = ms->retryAfterMs[i - 1u];
      ms->consecFails[i] = ms->consecFails[i - 1u];
    }
    if (cnt < kMaxWifiProfiles) cnt++;
  }
  ms->saved.entries[0] = rec;
  ms->retryAfterMs[0] = 0;
  ms->consecFails[0] = 0;
  ms->saved.magic = kWifiPersistV2Magic;
  ms->saved.version = kWifiPersistV2Ver;
  ms->saved.count = cnt;
  ms->saved.checksum = wifi_persist_table_checksum(ms->saved);
  ms->lastUpSlotPlus1 = (cnt > 0u) ? 1u : 0u;
  gCachedCred = ms->saved.entries[0];
  gCachedCredValid = (cnt > 0u);
}

void log(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void log(int level, const char *fmt, ...) {
  char line[160]; va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
  native_wifi_logf(level, "%s", line);
}

// ---- events to the framework: class IEEE 802.11 (6), subclass 1, data starting with the interface name ----
void post_event(uint32_t code, const void *payload, size_t length) {
  char name[16] = "en0";
  struct kev_msg msg; memset(&msg, 0, sizeof msg);
  msg.vendor_code = KEV_VENDOR_APPLE; msg.kev_class = 6; msg.kev_subclass = 1; msg.event_code = code;
  msg.dv[0].data_length = sizeof name; msg.dv[0].data_ptr = name;
  msg.dv[1].data_length = static_cast<uint32_t>(length); msg.dv[1].data_ptr = const_cast<void *>(payload);
  const int error = sheng_kev_post(&msg);
  if (code != kEvScanDone || error) log(6, "wifi-net: event %u bytes %u -> %d", code, static_cast<unsigned>(length), error);
}
// link state for the network configuration: the interface's flags and the stack's own link events
void post_link(bool up) {
  gLinkUpMs = up ? continuous_ms() : 0;
#if SHENG_WIFI_ETHERNET
  sheng_ethernet_wifi_link(up);   // the family posts the link events and sets the interface's flags
#else
  if (!gIf) return;
  ifnet_set_flags(gIf, up ? IFF_RUNNING : 0, IFF_RUNNING);
  struct { struct net_event_data data; } payload; memset(&payload, 0, sizeof payload);
  payload.data.if_family = IFNET_FAMILY_ETHERNET; payload.data.if_unit = 0; snprintf(payload.data.if_name, sizeof payload.data.if_name, "en");
  struct kev_msg msg; memset(&msg, 0, sizeof msg);
  msg.vendor_code = KEV_VENDOR_APPLE; msg.kev_class = KEV_NETWORK_CLASS; msg.kev_subclass = KEV_DL_SUBCLASS; msg.event_code = up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF;
  msg.dv[0].data_length = sizeof payload; msg.dv[0].data_ptr = &payload;
  sheng_kev_post(&msg);
#endif
}

volatile uint64_t gRssiRefreshAtMs = 0;
volatile uint32_t gRssiRefreshLeft = 0;

void post_link_down(bool involuntary, int reason) {
  __atomic_store_n(&gRssiRefreshLeft, 0u, __ATOMIC_RELEASE);
  post_link(false);
  link_event ev{}; ev.down = 1; ev.involuntary = involuntary; ev.reason = static_cast<uint32_t>(reason);
  post_event(kEvLinkChanged, &ev, sizeof ev);
  post_event(kEvSsidChanged, nullptr, 0); post_event(kEvBssidChanged, nullptr, 0);
}
void post_association_result() {
  if (gAssocModern) {
    assoc_event27 event{}; event.result = gAssocResult; event.has_result = 1;
    nw_wifi_status current; nw_wifi_status_get(&current);
    memcpy(event.attempts[0], current.bssid, 6);
    post_event(kEvAssocDone, &event, sizeof event);
  } else post_event(kEvAssocDone, nullptr, 0);
}
void disconnect_user(bool force = false) {
  // The unattended test join (wifi-aj=2) keeps its network: the wireless daemon, which did not make this association, asks to
  // leave it within seconds (run108: joined three times, "link lost: reason 3" four times, no address).
  if (gKeepJoin && !force) { log(6, "wifi-net: a disconnect request is not carried out (wifi-aj=2)"); return; }
  if (!force && (gAutoJoined || gAutoJoinInFlight)) {
    ++gPersistIgnDisassoc;
    if (gPersistIgnDisassoc <= 8 || (gPersistIgnDisassoc % 32) == 0) {
      log(6, "wifi-net: keep persisted auto-join (ignoring daemon leave #%u)", gPersistIgnDisassoc);
    }
    return;
  }
  const bool pending = __atomic_exchange_n(&gJoinPending, false, __ATOMIC_ACQ_REL);
  gUserJoin = true; gLinkSuppressed = true; gAssocResult = kAssocFailed;
  gAutoJoined = false; gAutoJoinInFlight = false; gAutoJoinSlotPlus1 = 0u;
  if (!force) gUserExplicitLeave = true;
  if (gLock) { lck_mtx_lock(gLock); gPendingCredValid = false; lck_mtx_unlock(gLock); }
  nw_wifi_disconnect();
  sheng_wifi_wake();
  // A requested disconnect suppresses the station's link_lost callback. Notify
  // both BSD and Apple80211 here, before asynchronous firmware teardown completes.
  log(6, "wifi-net: explicit link down (force=%u)", force ? 1u : 0u);
  post_link_down(false, 0);
  if (pending) post_association_result();
}
int drain_disconnect(bool force = false) {
  disconnect_user(force); sheng_wifi_wake();
  // Ioctls run on the requesting process, independently of the station worker.
  // Do not replace its one-slot DISCONNECT request with CONNECT before teardown.
  for (unsigned waited = 0; waited < 2000; waited += 10) {
    nw_wifi_status current; nw_wifi_status_get(&current);
    if (current.state < NW_STA_AUTH) return 0;
    IOSleep(10);
  }
  log(4, "wifi-net: disconnect did not drain within 2000 ms");
  return ETIMEDOUT;
}
void visible_status(nw_wifi_status &st) {
  nw_wifi_status_get(&st);
  if (!gPower || gLinkSuppressed) {
    st.state = NW_STA_IDLE; st.ssid_len = 0; memset(st.ssid, 0, sizeof st.ssid);
    memset(st.bssid, 0, sizeof st.bssid); st.freq_mhz = 0; st.signal_dbm = 0;
  }
}

// ---- what the module tells us ----
void on_scan_done() { if (__atomic_exchange_n(&gScanning, 0u, __ATOMIC_ACQ_REL) != 0u) { gScanCursor = 0; post_event(kEvScanDone, nullptr, 0); } }
// A scan answered from the cache finishes after the time a short scan takes: answered at once, the daemon asks again straight away.
thread_call_t gCachedScan;
void cached_scan_done(thread_call_param_t, thread_call_param_t) { on_scan_done(); }
// PERIDOT_F231_BPF_AND_RSSI: Track wifid attach + ensure valid RSSI in kEvLinkChanged/kRssi
volatile uint64_t gWifidSeenMs = 0;
volatile int gWifidPid = 0;
volatile bool gLinkRefreshPending = false;
volatile bool gLinkRefreshFull = false;
volatile uint64_t gLinkRefreshAtMs = 0;
int32_t gLastLinkEventRssi = 0;

static int32_t resolve_rssi(const nw_wifi_status &st) {
  if (st.signal_dbm < 0 && st.signal_dbm > -120) return st.signal_dbm;
  nw_bss_info b{};
  const int count = nw_wifi_bss_count();
  for (int i = 0; i < count; ++i) {
    if (!nw_wifi_bss_get(i, &b) && !memcmp(b.bssid, st.bssid, 6) &&
        b.signal_dbm < 0 && b.signal_dbm > -120) {
      return b.signal_dbm;
    }
  }
  return -50;
}

static void post_rssi_event(const nw_wifi_status &st) {
  const int32_t rssi = resolve_rssi(st);
  int32_t clamped = rssi;
  if (clamped < -120) clamped = -120;
  if (clamped > -1) clamped = -1;
  rssi_event27 ev{};
  ev.has_rssi = 1;
  ev.rssi = clamped;
  ev.has_per_core_rssi = 1;
  ev.core0_rssi = static_cast<int8_t>(clamped);
  ev.core1_rssi = static_cast<int8_t>(clamped);
  ev.has_snr = 1;
  ev.snr = static_cast<int16_t>(clamped > -95 ? clamped + 95 : 0);
  ev.has_noise = 1;
  ev.noise = static_cast<int16_t>(-95);
  gLastLinkEventRssi = clamped;
  post_event(kEvRssiChanged, &ev, sizeof ev);
}

static void post_link_quality(const nw_wifi_status &st) {
  const int32_t rssi = resolve_rssi(st);
  link_event ev{};
  ev.down = 0;
  ev.rssi = rssi;
  ev.noise = static_cast<uint16_t>(-95);
  ev.snr = static_cast<uint16_t>(rssi > -95 ? rssi + 95 : 0);
  gLastLinkEventRssi = rssi;
  post_event(kEvLinkChanged, &ev, sizeof ev);
}

static void note_wifid_caller() {
  if (__atomic_load_n(&gWifidSeenMs, __ATOMIC_ACQUIRE) != 0) return;
  char pn[16] = {};
  const int pid = proc_selfpid();
  proc_name(pid, pn, sizeof pn);
  if (!strcmp(pn, "wifid")) {
    gWifidPid = pid;
    const uint64_t now = continuous_ms();
    if (__atomic_exchange_n(&gWifidSeenMs, now, __ATOMIC_ACQ_REL) == 0) {
      log(6, "wifi-net: wifid[%d] attached to en0", pid);
      nw_wifi_status cur{}; nw_wifi_status_get(&cur);
      if (cur.state == NW_STA_UP) {
        gLinkRefreshFull = true;
        gLinkRefreshAtMs = now + 1500ULL;
        __atomic_store_n(&gLinkRefreshPending, true, __ATOMIC_RELEASE);
      }
    }
  }
}

void on_connect_done(int result) {
  if (!gPower || gLinkSuppressed) {
    log(6, "wifi-net: ignore join completion after explicit disconnect: %d", result);
    return;
  }
  nw_wifi_status snapshot; nw_wifi_status_get(&snapshot);
  if (result == NW_RES_OK && snapshot.state != NW_STA_UP) {
    log(6, "wifi-net: ignore authorization without an active link"); return;
  }
  gAssocResult = result == NW_RES_OK ? kAssocOk : result == NW_RES_BAD_KEY ? kAssocBadKey : result == NW_RES_TIMEOUT ? kAssocTimeout : kAssocFailed;
  const bool pending = __atomic_exchange_n(&gJoinPending, false, __ATOMIC_ACQ_REL);
  log(6, "wifi-net: join finished: module result %d", result);
  post_link(result == NW_RES_OK);
  if (pending) post_association_result();
  if (result == NW_RES_OK) {
    __atomic_store_n(&gPersistLinkLostMs, 0ULL, __ATOMIC_RELEASE);
    if (gLock) {
      lck_mtx_lock(gLock);
      WifiPersistMultiState *ms = gMultiPersist;
      if (gPendingCredValid) {
        gSaveCred = gPendingCred;
        gSaveCred.freq_mhz = snapshot.freq_mhz;
        gPendingCredValid = false;
        gAutoJoined = false;
        gAutoJoinInFlight = false;
        gAutoJoinSlotPlus1 = 0u;
        gUserExplicitLeave = false;
        if (ms) ms->lastUpSlotPlus1 = 1u;
        if (gPersistEnabled) __atomic_store_n(&gPersistOp, 1u, __ATOMIC_RELEASE);
      } else if (gAutoJoinInFlight) {
        gAutoJoined = true;
        gAutoJoinInFlight = false;
        ++gPersistOk;
        const uint32_t sp1 = gAutoJoinSlotPlus1;
        gAutoJoinSlotPlus1 = 0u;
        if (ms && sp1 > 0u && sp1 <= ms->saved.count) {
          const uint32_t idx = sp1 - 1u;
          ms->consecFails[idx] = 0u;
          ms->retryAfterMs[idx] = 0ULL;
          ms->lastUpSlotPlus1 = sp1;
          if (idx > 0u || (snapshot.freq_mhz != 0u && ms->saved.entries[idx].freq_mhz != snapshot.freq_mhz)) {
            gSaveCred = ms->saved.entries[idx];
            if (snapshot.freq_mhz != 0u) gSaveCred.freq_mhz = snapshot.freq_mhz;
            if (gPersistEnabled) __atomic_store_n(&gPersistOp, 1u, __ATOMIC_RELEASE);
          }
        }
      } else if (ms && snapshot.ssid_len > 0u) {
        for (uint32_t i = 0; i < ms->saved.count; ++i) {
          if (ms->saved.entries[i].ssid_len == snapshot.ssid_len &&
              !memcmp(ms->saved.entries[i].ssid, snapshot.ssid, snapshot.ssid_len)) {
            ms->lastUpSlotPlus1 = i + 1u;
            break;
          }
        }
      }
      lck_mtx_unlock(gLock);
    }
    post_event(kEvSsidChanged, nullptr, 0); post_event(kEvBssidChanged, nullptr, 0);
    nw_wifi_status st; nw_wifi_status_get(&st);
    post_link_quality(st);
    // PERIDOT_F453_RSSI_EVENT: Send clean event 39 (APPLE80211_M_RSSI_CHANGED) without WiFiNetwork
    // object so wifid LQM serialization succeeds and SpringBoard updates Wi-Fi signal bars.
    // Schedule follow-ups at +1.5s and +6.5s to clear wifid's 4.5s EventRate throttle window.
    post_rssi_event(st);
    gRssiRefreshAtMs = continuous_ms() + 1500ULL;
    __atomic_store_n(&gRssiRefreshLeft, 2u, __ATOMIC_RELEASE);
  } else {
    if (gLock) {
      lck_mtx_lock(gLock);
      gPendingCredValid = false;
      gAutoJoinInFlight = false;
      gAutoJoined = false;
      gAutoJoinSlotPlus1 = 0u;
      if (pending && gMultiPersist) {
        gMultiPersist->userPauseUntilMs = continuous_ms() + 5000ULL;
      }
      lck_mtx_unlock(gLock);
    }
  }
}
void on_link_lost(int reason) {
  log(6, "wifi-net: link lost: reason %d", reason);
  gAssocResult = kAssocFailed;
  gAutoJoinInFlight = false;
  gAutoJoined = false;
  __atomic_store_n(&gPersistLinkLostMs, continuous_ms(), __ATOMIC_RELEASE);
  post_link_down(true, reason);
}
void on_link_update(const nw_wifi_status *status) {
  if (!gPower || gLinkSuppressed || status->state != NW_STA_UP || status->signal_dbm >= 0) return;
  post_rssi_event(*status);
}
// What the address configuration exchanges, as it crosses the interface: DHCP messages (type, transaction, offered address) and ARP, the first
// ones of each direction, and per-kind counts for the traffic line.
struct Kinds { uint32_t arp, ip4, dhcp, ip6, other; } gKindsIn, gKindsOut;
void note_frame(const uint8_t *e, size_t n, bool out) {
  Kinds &k = out ? gKindsOut : gKindsIn; const unsigned type = n >= 14 ? (e[12] << 8 | e[13]) : 0; const char *dir = out ? "out" : "in";
  if (type == 0x0806) {
    k.arp++; static unsigned shown[2];
    if (n >= 42 && shown[out]++ < 12) log(6, "wifi-net: arp %s op %u %u.%u.%u.%u asks %u.%u.%u.%u", dir, e[21], e[28], e[29], e[30], e[31], e[38], e[39], e[40], e[41]);
    return; }
  if (type == 0x86dd) { k.ip6++; return; }
  if (type != 0x0800 || n < 34) { k.other++; return; }
  k.ip4++; const uint8_t *ip = e + 14; const unsigned ihl = (ip[0] & 15) * 4;
  if (ip[9] != 17 || n < 14 + ihl + 8) return;
  const uint8_t *udp = ip + ihl; const unsigned sp = udp[0] << 8 | udp[1], dp = udp[2] << 8 | udp[3];
  if (!((sp == 67 || sp == 68) && (dp == 67 || dp == 68))) return;
  k.dhcp++; const uint8_t *b = udp + 8; const size_t bl = n - (b - e); unsigned msg = 0;
  for (size_t o = 240; bl >= 240 && o + 2 <= bl && b[o] != 255; o += b[o] ? 2 + b[o + 1] : 1) if (b[o] == 53 && o + 2 < bl) { msg = b[o + 2]; break; }
  static unsigned shown[2]; if (shown[out]++ < 24 && bl >= 240)
    log(6, "wifi-net: dhcp %s type %u xid %02x%02x%02x%02x flags %02x%02x to %02x:%02x:%02x:%02x:%02x:%02x yiaddr %u.%u.%u.%u", dir, msg, b[4], b[5], b[6], b[7], b[10], b[11],
        e[0], e[1], e[2], e[3], e[4], e[5], b[16], b[17], b[18], b[19]);
  // An offer or acknowledgement: the network settings the server hands out (mask, router, name servers, lease), to tell a server that
  // gives no IPv4 name server from a client that drops one.
  if (out || (msg != 2 && msg != 5)) return;
  char opts[124]; int at = 0;   // fits the 160-byte log line
  for (size_t o = 240; o + 2 <= bl && b[o] != 255 && at >= 0 && at < static_cast<int>(sizeof opts) - 24; o += b[o] ? 2 + b[o + 1] : 1) {
    if (!b[o]) continue;
    const unsigned code = b[o], len = b[o + 1]; const uint8_t *v = b + o + 2;
    if (o + 2 + len > bl) break;
    if ((code == 1 || code == 3 || code == 6 || code == 54) && len >= 4)
      for (unsigned i = 0; i + 4 <= len && at < static_cast<int>(sizeof opts) - 24; i += 4)
        at += snprintf(opts + at, sizeof opts - at, " %u=%u.%u.%u.%u", code, v[i], v[i + 1], v[i + 2], v[i + 3]);
    else if (code == 51 && len == 4) at += snprintf(opts + at, sizeof opts - at, " 51=%u", v[0] << 24 | v[1] << 16 | v[2] << 8 | v[3]);
    else at += snprintf(opts + at, sizeof opts - at, " %u", code);
  }
  log(6, "wifi-net: dhcp %s type %u options%s", dir, msg, opts);
}
// Receive measurements (log-wifi=1; nothing is read or counted without it).
inline uint64_t rx_now() { return gRxProfile ? mach_absolute_time() : 0; }
// Whether TCP segments reach the stack in sequence order, and how old a gap in the sequence is when its first byte arrives. A frame the
// radio delivered late (a retry inside the block acknowledgement window) follows within milliseconds; a segment lost before the radio,
// or dropped on this board, comes back with the sender's retransmission a round trip later. Flows are told apart by a hash of the
// source address and the ports; the eight most recent are followed, and of each only its oldest open gap.
struct TcpFlow { uint32_t key, next, gap, stamp; uint64_t opened; };
struct { uint32_t inOrder, ahead, late, clock, closed[5]; TcpFlow flow[8]; } gTcp;
void note_order(const uint8_t *e, size_t n) {
  if (n < 14 + 20 + 20) return;
  const unsigned type = e[12] << 8 | e[13]; const uint8_t *ip = e + 14, *tcp; uint32_t key; unsigned payload;
  if (type == 0x0800) {
    const unsigned ihl = (ip[0] & 15) * 4, total = ip[2] << 8 | ip[3];
    if (ip[0] >> 4 != 4 || ihl < 20 || ip[9] != 6 || (ip[6] & 0x3f) || ip[7] || n < 14 + ihl + 20) return;   // TCP, not a fragment
    tcp = ip + ihl; const unsigned header = ihl + (tcp[12] >> 4) * 4;
    if (total < header) return;
    payload = total - header; memcpy(&key, ip + 12, 4);
  } else if (type == 0x86dd) {
    const unsigned length = ip[4] << 8 | ip[5];
    if (ip[0] >> 4 != 6 || ip[6] != 6 || n < 14 + 40 + 20) return;   // TCP right after the fixed header
    tcp = ip + 40; const unsigned header = (tcp[12] >> 4) * 4;
    if (length < header) return;
    payload = length - header; memcpy(&key, ip + 20, 4);
  } else return;
  if (!payload) return;
  uint32_t ports; memcpy(&ports, tcp, 4); key = (key ^ ports) * 2654435761u; if (!key) key = 1;
  const uint32_t seq = static_cast<uint32_t>(tcp[4]) << 24 | tcp[5] << 16 | tcp[6] << 8 | tcp[7], end = seq + payload;
  TcpFlow *flow = nullptr, *oldest = &gTcp.flow[0];
  for (TcpFlow &f : gTcp.flow) {
    if (f.key == key) { flow = &f; break; }
    if (static_cast<int32_t>(f.stamp - oldest->stamp) < 0) oldest = &f;
  }
  const uint32_t stamp = ++gTcp.clock;
  if (!flow) { *oldest = TcpFlow{key, end, 0, stamp, 0}; return; }
  flow->stamp = stamp;
  const int32_t ahead = static_cast<int32_t>(seq - flow->next);
  if (ahead == 0) { gTcp.inOrder++; flow->next = end; return; }
  if (ahead > 0) {   // sequence space was skipped: a gap opens
    gTcp.ahead++;
    if (!flow->opened) { flow->opened = mach_absolute_time(); flow->gap = flow->next; }
    flow->next = end; return;
  }
  gTcp.late++;       // below the highest byte seen: a late or repeated segment
  if (flow->opened && static_cast<int32_t>(seq - flow->gap) <= 0 && static_cast<int32_t>(end - flow->gap) > 0) {
    uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - flow->opened, &ns);
    gTcp.closed[ns < 2000000 ? 0 : ns < 10000000 ? 1 : ns < 50000000 ? 2 : ns < 150000000 ? 3 : 4]++;
    flow->opened = 0;
  }
  if (static_cast<int32_t>(end - flow->next) > 0) flow->next = end;
}
void free_rx_list(mbuf_t list) {
  while (list) {
    mbuf_t packet = list; list = mbuf_nextpkt(packet);
    mbuf_setnextpkt(packet, nullptr); mbuf_freem(packet);
  }
}
// The traffic thread, once a second: spare packets that no batch took back during that second go back to the system.
void age_rx_spares() {
  static uint32_t seen;
  const uint32_t batches = gRxBatches;
  if (batches == seen) free_rx_list(__atomic_exchange_n(&gRxSpareParked, static_cast<mbuf_t>(nullptr), __ATOMIC_ACQ_REL));
  seen = batches;
}
void flush_rx() {
  if (gRxHead) {
    mbuf_t packets = gRxHead; const uint32_t count = gRxPendingPackets;
    gRxHead = gRxTail = nullptr; gRxPendingPackets = 0;
#if SHENG_WIFI_ETHERNET
    gRxPendingBytes = 0;
    const uint64_t began = rx_now();
    const unsigned submitted = sheng_receive_ethernet_batch(packets);
    gRxTime.input += rx_now() - began;
    gRxBatches++; if (count > gRxLargestBatch) gRxLargestBatch = count;
    gRxBatchSizes[count >= 64 ? 6 : count >= 32 ? 5 : count >= 16 ? 4 : count >= 8 ? 3 : count >= 4 ? 2 : count >= 2 ? 1 : 0]++;
    gRxFrames += submitted;
    if (submitted < count) { gRxErrors += count - submitted; gRxLastError = ENXIO; }
#else
    const uint32_t bytes = gRxPendingBytes;
    gRxPendingBytes = 0;
    struct ifnet_stat_increment_param inc{}; inc.packets_in = count; inc.bytes_in = bytes;
    const uint64_t began = rx_now();
    const errno_t error = ifnet_input(gIf, packets, &inc);
    gRxTime.input += rx_now() - began;
    gRxBatches++; if (count > gRxLargestBatch) gRxLargestBatch = count;
    gRxBatchSizes[count >= 64 ? 6 : count >= 32 ? 5 : count >= 16 ? 4 : count >= 8 ? 3 : count >= 4 ? 2 : count >= 2 ? 1 : 0]++;
    if (error) { gRxErrors += count; gRxLastError = error; } else gRxFrames += count;
#endif
  }
  // The spare packets of a refill (at most 15) wait for the next batch instead of being freed and allocated again around every
  // batch of a few frames. They are parked where the traffic thread finds them: it frees them when a second passes without a batch.
  if (gRxSpare) {
    free_rx_list(__atomic_exchange_n(&gRxSpareParked, gRxSpare, __ATOMIC_ACQ_REL));
    gRxSpare = nullptr;
  }
}
mbuf_t allocate_rx(size_t length) {
  if (length <= 2048) {
    if (!gRxSpare) gRxSpare = __atomic_exchange_n(&gRxSpareParked, static_cast<mbuf_t>(nullptr), __ATOMIC_ACQ_REL);
    if (!gRxSpare) {
      unsigned chunks = 1;
      if (!mbuf_allocpacket_list(16, MBUF_DONTWAIT, 2048, &chunks, &gRxSpare)) gRxBulkAllocations++;
    }
    if (gRxSpare) {
      mbuf_t packet = gRxSpare; gRxSpare = mbuf_nextpkt(packet);
      mbuf_setnextpkt(packet, nullptr); return packet;
    }
  }
  mbuf_t packet = nullptr;
  if (mbuf_allocpacket(MBUF_DONTWAIT, length, nullptr, &packet)) return nullptr;
  return packet;
}
void note_packet(void *context, size_t length, nw_packet_reader reader, bool out) {
  uint8_t header[64]; const size_t peek = length < sizeof(header) ? length : sizeof(header);
  if (reader(context, 0, header, peek)) return;
  bool dhcp = false;
  if (peek >= 42 && header[12] == 8 && header[13] == 0 && header[23] == 17) {
    const unsigned offset = 14 + (header[14] & 15) * 4;
    if (offset + 4 <= peek) {
      const unsigned source = header[offset] << 8 | header[offset + 1], destination = header[offset + 2] << 8 | header[offset + 3];
      dhcp = (source == 67 || source == 68) && (destination == 67 || destination == 68);
    }
  }
  if (dhcp && length <= 2000) {
    uint8_t frame[2000]; if (!reader(context, 0, frame, length)) note_frame(frame, length, out);
  } else note_frame(header, peek, out);
}
void on_rx_packet(void *context, size_t length, nw_packet_reader reader) {
#if SHENG_WIFI_ETHERNET
  if (!gIf) gIf = sheng_ethernet_ifnet();
#endif
  if (!gIf || length < 14) return;
  // Two bytes ahead of the Ethernet header put the IP header on a 4-byte boundary. The packet may come back as a chain (a frame larger
  // than one cluster, or no large cluster free): each buffer gets only what fits in it. Setting the whole length on the first one (as
  // before) let the stack read past that buffer's end (i469: a data abort in m_copydata reading across a page).
  enum : size_t { Align = 2 };
  const uint64_t began = rx_now();
  mbuf_t m = allocate_rx(length + Align);
  if (!m && gRxHead) {
    // Hand already received packets to the input thread before retrying once.
    flush_rx(); gRxAllocRetries++; m = allocate_rx(length + Align);
  }
  if (!m) { gRxNoBuffer++; return; }
  const uint64_t allocated = rx_now();
  if (length > gRxLongest) gRxLongest = static_cast<uint32_t>(length);
  if (mbuf_next(m)) gRxChains++;
  size_t done = 0; bool first = true;
  for (mbuf_t n = m; n; n = mbuf_next(n)) {
    size_t room = mbuf_maxlen(n) - mbuf_leadingspace(n);
    if (first) { if (room < Align + 14) break; mbuf_setdata(n, static_cast<uint8_t *>(mbuf_datastart(n)) + mbuf_leadingspace(n) + Align, 0); room -= Align; }
    const size_t take = length - done < room ? length - done : room;
    if (reader(context, done, mbuf_data(n), take)) { done = 0; break; }
    mbuf_setlen(n, take); done += take; first = false;
  }
  if (done != length) { gRxNoBuffer++; mbuf_freem(m); return; }
  gRxTime.alloc += allocated - began; gRxTime.copy += rx_now() - allocated;
  // What the frame is, read from the copy and not a second time from the module's buffer: that one is device memory, which this
  // board maps uncached for the CPU. The first buffer holds the whole frame unless it took a chain.
  const uint8_t *frame = static_cast<const uint8_t *>(mbuf_data(m)); const size_t held = mbuf_len(m);
  note_frame(frame, held, false);
  if (gRxProfile) note_order(frame, held);
#if SHENG_WIFI_ETHERNET
  // PeridotNetworkInterface removes the Ethernet header after servicing its input tap.
  mbuf_pkthdr_setlen(m, length);
#else
  mbuf_pkthdr_setlen(m, length); mbuf_pkthdr_setrcvif(m, gIf);
  // PERIDOT_F231_BPF_AND_RSSI: Deliver inbound frames to BPF listeners (IPConfiguration ARP/DHCP/ACD).
  bpf_tap_in(gIf, DLT_EN10MB, m, nullptr, 0);
  mbuf_pkthdr_setheader(m, mbuf_data(m)); mbuf_adj(m, 14);   // the stack wants the Ethernet header apart from the payload
#endif
  mbuf_setnextpkt(m, nullptr);
  if (gRxTail) mbuf_setnextpkt(gRxTail, m); else gRxHead = m;
  gRxTail = m; gRxPendingPackets++; gRxPendingBytes += static_cast<uint32_t>(length);
  if (gRxPendingPackets >= 64) flush_rx();
}
int flat_read(void *context, size_t offset, void *destination, size_t length) { memcpy(destination, static_cast<uint8_t *>(context) + offset, length); return 0; }
void on_rx(const uint8_t *eth, size_t length) { on_rx_packet(const_cast<uint8_t *>(eth), length, flat_read); }
const struct nw_wifi_events gEvents = { on_scan_done, on_connect_done, on_link_lost, on_rx, flush_rx, on_rx_packet, on_link_update };

// ---- the interface ----
int mbuf_read(void *context, size_t offset, void *destination, size_t length) { return mbuf_copydata(static_cast<mbuf_t>(context), offset, length, destination); }
#if SHENG_WIFI_ETHERNET
// nw_mainline accepts 256 packets or 512 KiB; 256 * 2000 B <= 512 KiB.
constexpr unsigned kTxLimit = 256, kTxBatch = 32;
static_assert(kTxLimit * 2000 <= 512 * 1024, "frame credits fit the byte limit");
unsigned txInFlight;
extern "C" unsigned sheng_wifi_tx_room(void) {
  const unsigned used = __atomic_load_n(&txInFlight, __ATOMIC_ACQUIRE);
  if (used >= kTxLimit) return 0;
  return kTxLimit - used < kTxBatch ? kTxLimit - used : kTxBatch;
}
void returnTxCredit() {
  const unsigned before = __atomic_fetch_sub(&txInFlight, 1u, __ATOMIC_ACQ_REL);
  if (before == kTxLimit || before == kTxLimit - kTxBatch + 1) sheng_wifi_resume_output();
}
void mbuf_release(void *context) {
  mbuf_freem(static_cast<mbuf_t>(context));
  returnTxCredit();
}
errno_t if_output(ifnet_t, mbuf_t m) {
  size_t length = mbuf_pkthdr_len(m);
  if (length >= 14 && length <= 2000) {
    if (mbuf_len(m) >= length) note_frame(static_cast<const uint8_t *>(mbuf_data(m)), length, true);
    else note_packet(m, length, mbuf_read, true);
    __atomic_fetch_add(&txInFlight, 1u, __ATOMIC_ACQ_REL);
    const int result = nw_wifi_tx_packet(m, length, mbuf_read, mbuf_release);
    if (!result) { sheng_wifi_wake(); return 0; }
    returnTxCredit();
    if (gTxRefused++ < 8) log(6, "wifi-net: transmit refused (%d)", result);
  }
  mbuf_freem(m);
  return length < 14 || length > 2000 ? EMSGSIZE : ENOBUFS;
}
#else
void mbuf_release(void *context) { mbuf_freem(static_cast<mbuf_t>(context)); }
errno_t if_output(ifnet_t, mbuf_t m) {
  size_t length = mbuf_pkthdr_len(m);
  if (length >= 14 && length <= 2000) {
    if (mbuf_len(m) >= length) note_frame(static_cast<const uint8_t *>(mbuf_data(m)), length, true);
    else note_packet(m, length, mbuf_read, true);
    if (gIf) bpf_tap_out(gIf, DLT_EN10MB, m, nullptr, 0);
    if (nw_wifi_tx_packet(m, length, mbuf_read, mbuf_release)) { if (gTxRefused++ < 8) log(6, "wifi-net: a frame was dropped (queue full)"); }
    else {ifnet_stat_increment_out(gIf, 1, static_cast<uint32_t>(length), 0); sheng_wifi_wake(); return 0;}
  }
  mbuf_freem(m);
  return 0;
}
#endif
void if_event_stub(ifnet_t, const struct kev_msg *) {}
#if SHENG_WIFI_ETHERNET
int ethernet_output(mbuf_t m) { return if_output(gIf, m); }
#endif

// ---- Apple80211 ----
void fill_channel(channel &c, uint32_t mhz) {
  c.version = 1;
  if (mhz >= 4900) { c.channel = (mhz - 5000) / 5; c.flags = 0x2 | 0x10; } else { c.channel = mhz == 2484 ? 14 : (mhz - 2407) / 5; c.flags = 0x2 | 0x8; }
}
// The time the network was heard goes out with the record: now on the clock that counts sleep, less the age (WifiScanResult.h).
void fill_result(scan_result &r, const nw_bss_info &b, uint32_t requestBytes) {
  memset(&r, 0, sizeof r); r.version = 1; fill_channel(r.ch, b.freq_mhz); r.noise_known = 1; r.noise = -95; r.rssi = b.signal_dbm; r.snr = b.signal_dbm + 95;
  r.beacon_interval = b.beacon_int; r.capability = b.caps; memcpy(r.bssid, b.bssid, 6); r.ssid_length = b.ssid_len; memcpy(r.ssid, b.ssid, 32);
  uint64_t now = 0; absolutetime_to_nanoseconds(mach_continuous_time(), &now);
  sheng_wifi_scan_result_stamp(&r, b.ie, b.ie_len, b.age_ms, now, requestBytes);
  r.rate_count = 0;
}
int copy_out(const apple80211req &rq, const void *src, size_t size) {
  if (rq.req_len == 0 || !rq.req_data) return EINVAL;
  const size_t n = rq.req_len < size ? rq.req_len : size;
  if (rq.req_kernel) { memcpy(reinterpret_cast<void *>(rq.req_data), src, n); return 0; }
  return copyout(src, rq.req_data, n);
}
// A get that gives no buffer takes a single value in req_val; one with a buffer gets {version, value}.
int answer_value(apple80211req &rq, uint32_t value) {
  if (rq.req_len == 0 || !rq.req_data) { rq.req_val = static_cast<int32_t>(value); return 0; }
  const uint32_t w[2] = { 1, value }; return copy_out(rq, w, sizeof w);
}
// The raw bytes, their length in req_len.
int answer_bytes(apple80211req &rq, const void *src, uint32_t size) {
  if (!rq.req_data) return EINVAL;
  const uint32_t n = rq.req_len < size ? rq.req_len : size; rq.req_len = size;
  // A request the kernel made (the user client's) carries a kernel buffer: copyout refuses it with EFAULT.
  if (rq.req_kernel) { memcpy(reinterpret_cast<void *>(rq.req_data), src, n); return 0; }
  return copyout(src, rq.req_data, n);
}
int copy_in(const apple80211req &rq, void *dst, size_t size) {
  if (!rq.req_data) return EINVAL;
  memset(dst, 0, size);
  const size_t n = rq.req_len < size ? rq.req_len : size;
  if (rq.req_kernel) { memcpy(dst, reinterpret_cast<const void *>(rq.req_data), n); return 0; }
  return copyin(rq.req_data, dst, n);
}
int copy_association(const apple80211req &rq, assoc_parameters &out) {
  // Select only an observed wire layout, never infer it from credential contents.
  if (rq.req_len != sizeof(assoc_request) && rq.req_len != sizeof(assoc_request27)) {
    log(4, "wifi-net: unsupported association layout: %u bytes", rq.req_len);
    return EINVAL;
  }
  union { assoc_request legacy; assoc_request27 current; } wire;
  int error = copy_in(rq, &wire, sizeof wire);
  if (!error) {
    if (rq.req_len == sizeof(assoc_request27)) {
      if (wire.current.version != 1) error = EINVAL;
      else { out = wire.current.network; gAuthUpper = wire.current.auth_upper; log(6, "wifi-net: join auth lower %x upper %x", wire.current.auth_lower, wire.current.auth_upper); }
    } else {
      if (wire.legacy.version != 1) error = EINVAL;
      else { out = wire.legacy.network; gAuthUpper = wire.legacy.auth_upper; log(6, "wifi-net: join auth lower %x upper %x", wire.legacy.auth_lower, wire.legacy.auth_upper); }
    }
  }
  memset(&wire, 0, sizeof wire);
  return error;
}
unsigned gResultsShown;
// The regulatory country as the access points announce it (802.11d: the Country element, id 7, of the strongest network that has one), else "XX".
void country(char cc[3]) {
  cc[0] = 'X'; cc[1] = 'X'; cc[2] = 0; int best = -200; nw_bss_info b;
  for (int i = 0, n = nw_wifi_bss_count(); i < n; ++i) {
    if (nw_wifi_bss_get(i, &b) || b.signal_dbm <= best) continue;
    for (unsigned o = 0; o + 2 <= b.ie_len && o + 2 + b.ie[o + 1] <= b.ie_len; o += 2 + b.ie[o + 1])
      if (b.ie[o] == 7 && b.ie[o + 1] >= 2 && b.ie[o + 2] >= 'A' && b.ie[o + 2] <= 'Z' && b.ie[o + 3] >= 'A' && b.ie[o + 3] <= 'Z') {
        cc[0] = static_cast<char>(b.ie[o + 2]); cc[1] = static_cast<char>(b.ie[o + 3]); best = b.signal_dbm; break; }
  }
}
int map_state(unsigned s) { switch (s) { case NW_STA_SCANNING: return 1; case NW_STA_AUTH: return 2; case NW_STA_ASSOC: case NW_STA_KEYS: return 3; case NW_STA_UP: return 4; default: return 0; } }

static uint32_t gLastPhyMode = 0;
static uint32_t gLastPhyFreq = 0;
static uint8_t gLastPhyBssid[6] = {0};

static uint32_t active_phy_mode(const nw_wifi_status &st) {
  bool found = false, hasHE = false, hasVHT = false, hasHT = false;
  const int count = nw_wifi_bss_count();
  nw_bss_info b;
  for (int i = 0; i < count; ++i) {
    if (nw_wifi_bss_get(i, &b) != 0) continue;
    if (memcmp(b.bssid, st.bssid, 6) != 0) continue;
    found = true;
    const uint8_t *p = b.ie;
    const uint8_t *end = b.ie + (b.ie_len <= sizeof b.ie ? b.ie_len : sizeof b.ie);
    while (p + 2 <= end) {
      const uint8_t eid = p[0];
      const uint8_t elen = p[1];
      if (p + 2 + elen > end) break;
      if (eid == 255 && elen >= 1 && p[2] == 35) hasHE = true;
      else if (eid == 191) hasVHT = true;
      else if (eid == 45) hasHT = true;
      p += 2 + elen;
    }
    break;
  }
  uint32_t mode = 0x8u; // 802.11g fallback
  if (hasHE) mode = 0x100u;                                  // 802.11ax (Wi-Fi 6)
  else if (hasVHT && st.freq_mhz >= 4900) mode = 0x80u;      // 802.11ac (Wi-Fi 5)
  else if (hasHT) mode = 0x10u;                              // 802.11n  (Wi-Fi 4)
  else if (found) mode = st.freq_mhz >= 4900 ? 0x2u : 0x8u;  // 11a / 11g
  else mode = st.freq_mhz >= 4900 ? 0x80u : 0x10u;           // BSS aged out fallback
  if (mode != gLastPhyMode || st.freq_mhz != gLastPhyFreq ||
      memcmp(gLastPhyBssid, st.bssid, 6) != 0) {
    gLastPhyMode = mode;
    gLastPhyFreq = st.freq_mhz;
    memcpy(gLastPhyBssid, st.bssid, 6);
    log(6, "wifi-net: phyMode active=0x%x (freq=%u he=%u vht=%u ht=%u found=%u)",
        mode, st.freq_mhz, hasHE ? 1u : 0u, hasVHT ? 1u : 0u, hasHT ? 1u : 0u, found ? 1u : 0u);
  }
  return mode;
}

int apple80211(bool set, apple80211req &rq) {
  nw_wifi_status st; visible_status(st);
  const int type = rq.req_type;
  // (not on the stack: the largest answer is 4824 bytes)
  union Out { uint8_t raw[5120]; channels_list chans; scan_result res; };
  Out *outp = static_cast<Out *>(IOMallocData(sizeof(Out)));
  if (!outp) return ENOMEM;
  memset(outp, 0, sizeof(Out));
  struct Free { Out *p; ~Free() { IOFreeData(p, sizeof(Out)); } } freeOut{outp};
  Out &out = *outp;
  uint32_t *w = reinterpret_cast<uint32_t *>(out.raw);
  if (set) {
    switch (type) {
    case kPower: {
      uint32_t in[6]; if (copy_in(rq, in, sizeof in)) return EFAULT;
      const bool newPower = in[2] != 0;
      const bool wasPower = gPower;
      gUserJoin = true;
      gPower = newPower;
      log(6, "wifi-net: power set %u (was=%u)", in[2], wasPower ? 1u : 0u);
      if (!newPower) {
        gUserDisabledRadio = true;
        disconnect_user(true);
        nw_wifi_power(0);
        sheng_wifi_wake();
      } else {
        gUserDisabledRadio = false;
        gUserExplicitLeave = false;
        nw_wifi_status cur; nw_wifi_status_get(&cur);
        // Do not call nw_wifi_power(1) if radio is already ON and joining/UP (nw_wifi_power clears connection!).
        if (!wasPower || cur.state < NW_STA_AUTH) {
          nw_wifi_power(1);
          sheng_wifi_wake();
        }
      }
      post_event(kEvPowerChanged, nullptr, 0);
      return 0; }
    case kScanReq: case kScanReqMultiple: {
      if (!gPower) return ENETDOWN;
      if (gLinkSuppressed) {
        nw_wifi_status current; nw_wifi_status_get(&current);
        if (current.state >= NW_STA_AUTH) return EBUSY; // preserve pending teardown
      }
      // The channels asked for go with it (WifiScan.h sheng_wifi_scan_frequencies): every band took longer than the scan is waited for.
      uint32_t ssidLength = 0, scanType = 0, frequencies = 0, mhz[SHENG_WIFI_SCAN_FREQUENCIES]; const uint8_t *ssid = nullptr;
      if (type == kScanReq) {
        const uint32_t copied = SHENG_WIFI_SCAN_ONE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY;
        if (copy_in(rq, out.raw, copied)) return EFAULT;
        memcpy(&ssidLength, out.raw + 16, 4); ssid = out.raw + 20; memcpy(&scanType, out.raw + 0x34, 4);
        frequencies = sheng_wifi_scan_frequencies(out.raw, rq.req_len < copied ? rq.req_len : copied, SHENG_WIFI_SCAN_ONE_CHANNEL_COUNT,
                                                  SHENG_WIFI_SCAN_ONE_CHANNELS, mhz);
      } else {
        // Names the networks (WifiScan.h): what airportd sends for a saved network it counts as hidden. The names stay in out.raw,
        // behind the channels read.
        const uint32_t copied = SHENG_WIFI_SCAN_MULTIPLE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY;
        static_assert(0x600 >= SHENG_WIFI_SCAN_MULTIPLE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY &&
                      0x600 + sizeof(sheng_wifi_scan_multiple) <= sizeof(Out), "parsed names fit behind the request");
        if (copy_in(rq, out.raw, copied)) return EFAULT;
        sheng_wifi_scan_multiple *names = reinterpret_cast<sheng_wifi_scan_multiple *>(out.raw + 0x600);
        const uint32_t held = rq.req_len < copied ? rq.req_len : copied;
        const int bad = sheng_wifi_scan_multiple_parse(out.raw, held, names);
        if (!bad) frequencies = sheng_wifi_scan_frequencies(out.raw, held, SHENG_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT, SHENG_WIFI_SCAN_MULTIPLE_CHANNELS, mhz);
        if (bad) return EINVAL;
        scanType = names->scan_type; sheng_wifi_scan_multiple_target(names, &ssid, &ssidLength);
      }
      { static unsigned said; if (said++ < 16) log(6, "wifi-net: scan request: scan type %u, ssid length %u, freqs %u, %d networks held", scanType, ssidLength, frequencies, nw_wifi_bss_count()); }
      // PERIDOT_F229_SCAN_DONE: Capability bit 46 (SHENG_WIFI_CAP_SCAN_DONE_EVENT) requires EVERY scan
      // request returning 0 to deliver kEvScanDone (APPLE80211_M_SCAN_DONE), including scanType == 3.
      // Returning 0 without posting kEvScanDone trapped iOS 27 wifid (once com.apple.wifi.plist had saved
      // networks) in an infinite 20s scan-timeout -> power-cycle recovery loop. Only serve scanType == 3
      // from cache when no explicit channel/SSID scan was requested AND at least one non-stale BSS is held,
      // and ALWAYS schedule cached_scan_done -> post_event(kEvScanDone).
      if (scanType == kScanTypeCached && frequencies == 0 && ssidLength == 0) {
        bool hasFresh = false;
        nw_bss_info b{};
        const int heldCount = nw_wifi_bss_count();
        for (int i = 0; i < heldCount; ++i) {
          if (!nw_wifi_bss_get(i, &b) && !sheng_wifi_held_stale(b.age_ms)) { hasFresh = true; break; }
        }
        if (hasFresh) {
          if (!gCachedScan) gCachedScan = thread_call_allocate(cached_scan_done, nullptr);
          __atomic_store_n(&gScanning, 1u, __ATOMIC_RELEASE);
          gScanCursor = 0; gResultsShown = 24;
          uint64_t at; clock_interval_to_deadline(150, kMillisecondScale, &at);
          thread_call_enter_delayed(gCachedScan, at);
          return 0;
        }
      }
      // A join under way or a new link keeps the channel: off it the access point's handshake frames and the DHCP answers are missed. On
      // a settled link the scan goes on the air unless its channels were just there (WifiScanPolicy.h). Otherwise the daemon gets the
      // held results.
      const uint64_t now = continuous_ms();
      if (st.state != NW_STA_UP) gLinkUpMs = 0; else if (!gLinkUpMs) gLinkUpMs = now;
      const bool activeJoin = __atomic_load_n(&gJoinPending, __ATOMIC_ACQUIRE) || gAutoJoinInFlight;
      const sheng_wifi_link link = st.state == NW_STA_UP ? ShengWifiLinkUp
          : (st.state >= NW_STA_AUTH && activeJoin) ? ShengWifiLinkJoining : ShengWifiLinkNone;
      if (!sheng_wifi_scan_on_air(&gAir, link, now - gLinkUpMs, nw_wifi_bss_count() > 0, mhz, frequencies, now)) {
        if (!gCachedScan) gCachedScan = thread_call_allocate(cached_scan_done, nullptr);
        static unsigned answered; if (++answered <= 8 || answered % 64 == 0) log(6, "wifi-net: scan %u while joined: answered from the cache", answered);
        __atomic_store_n(&gScanning, 1u, __ATOMIC_RELEASE); gScanCursor = 0; gResultsShown = 24; uint64_t at; clock_interval_to_deadline(250, kMillisecondScale, &at); thread_call_enter_delayed(gCachedScan, at); return 0; }
      if (gCachedScan) thread_call_cancel(gCachedScan);
      // (a request that meets a scan under way is merged into it by the module, and its own channels may not be visited)
      const bool merged = __atomic_load_n(&gScanning, __ATOMIC_ACQUIRE) != 0;
      gScanning = 1; gScanCursor = 0; gResultsShown = link == ShengWifiLinkNone ? 0 : 24;
      int result = nw_wifi_scan_frequencies(ssid && ssidLength && ssidLength <= 32 ? ssid : nullptr, ssid && ssidLength <= 32 ? ssidLength : 0,
                                            frequencies ? mhz : nullptr, frequencies);
      if (result) { __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); return ENETDOWN; }
      if (!merged) sheng_wifi_air_mark(&gAir, mhz, frequencies, now);
      sheng_wifi_wake(); return 0; }
    case kAssociate: {
      assoc_parameters a{};
      struct Clear { assoc_parameters &p; ~Clear() { memset(&p, 0, sizeof p); } } clear{a};
      int error = copy_association(rq, a); if (error) return error;
      if (!a.ssid_length || a.ssid_length > 32 || a.key_length > 64) return EINVAL;
      // The station accepts open networks, WPA passphrases and a 32-byte PMK.
      // Do not silently interpret an unknown cipher as a password or an open network.
      if (a.key_length && !((a.key_cipher == 6 && a.key_length == 32) ||
                            (a.key_cipher == 10 && a.key_length >= 8 && a.key_length <= 63))) return EINVAL;
      const bool hasBssid = (a.bssid[0] | a.bssid[1] | a.bssid[2] | a.bssid[3] | a.bssid[4] | a.bssid[5]) != 0;
      const bool hasKey = a.key_length != 0 && a.key_length <= 64;
      if (!gPower) return ENETDOWN;
      if (gCachedScan && thread_call_cancel(gCachedScan)) __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE);
      // Consult the physical snapshot too: a just-requested disconnect may not
      // have drained yet, even though getters already report the link as down.
      nw_wifi_status current; nw_wifi_status_get(&current);
      if (current.state >= NW_STA_AUTH) {
        // A matching name does not authenticate the supplied credential.
        // Each explicit request must obtain its own authorization result.
        log(6, "wifi-net: switching network: draining state %u", current.state);
        int error = drain_disconnect(true); if (error) return error;
        if (!gPower) return ENETDOWN;
      }
      char pass[65]; memset(pass, 0, sizeof pass); if (hasKey) memcpy(pass, a.key, a.key_length);
      // cipher 6: the daemon already derived the pairwise master key (32 bytes); the module takes it as 64 hex digits
      unsigned keyLength = a.key_length;
      if (hasKey && a.key_cipher == 6 && a.key_length == 32) { static const char hex[] = "0123456789abcdef"; for (int i = 0; i < 32; i++) { pass[2 * i] = hex[a.key[i] >> 4]; pass[2 * i + 1] = hex[a.key[i] & 15]; } keyLength = 64; }
      gAssocResult = kAssocPending; gAssocModern = rq.req_len == sizeof(assoc_request27);
      gUserJoin = true; gLinkSuppressed = false;
      gAutoJoined = false; gAutoJoinInFlight = false; gAutoJoinSlotPlus1 = 0u; gUserExplicitLeave = false; gUserDisabledRadio = false;
      __atomic_store_n(&gPersistLinkLostMs, 0ULL, __ATOMIC_RELEASE);
      if (gLock) {
        WifiPersistRecord rec{};
        rec.magic = kWifiPersistMagic;
        rec.version = kWifiPersistVer;
        rec.ssid_len = static_cast<uint8_t>(a.ssid_length);
        rec.key_len = static_cast<uint8_t>(hasKey ? keyLength : 0u);
        rec.keyed = hasKey ? 1u : 0u;
        rec.auth_upper = gAuthUpper;
        memcpy(rec.ssid, a.ssid, a.ssid_length);
        if (hasKey) memcpy(rec.key, pass, keyLength);
        rec.checksum = wifi_persist_checksum(rec);
        lck_mtx_lock(gLock);
        gPendingCred = rec;
        gPendingCredValid = true;
        lck_mtx_unlock(gLock);
        memset(&rec, 0, sizeof rec);
      }
      __atomic_store_n(&gJoinPending, true, __ATOMIC_RELEASE);
      // PERIDOT_F230_CLEAN_JOIN: log non-secret key shape (printable ASCII count + FNV-1a hash) to diagnose auth failures.
      uint32_t keyAscii = 0, keyFnv = 2166136261u;
      if (hasKey) {
        for (unsigned ki = 0; ki < keyLength; ++ki) {
          const uint8_t kc = static_cast<uint8_t>(pass[ki]);
          if (kc >= 0x20 && kc <= 0x7e) ++keyAscii;
          keyFnv ^= kc; keyFnv *= 16777619u;
        }
      }
      log(6, "wifi-net: join: layout %u, ssid length %u, bssid given %d, key length %u cipher %u ascii %u/%u kf 0x%08x",
          rq.req_len, a.ssid_length, hasBssid, a.key_length, a.key_cipher, keyAscii, hasKey ? keyLength : 0u, hasKey ? keyFnv : 0u);
      gKeyed = hasKey; int r = nw_wifi_connect(a.ssid, a.ssid_length, hasBssid ? a.bssid : nullptr, hasKey ? pass : nullptr, hasKey ? keyLength : 0);
      if (!r) sheng_wifi_wake();
      else {
        gAssocResult = kAssocFailed;
        __atomic_store_n(&gJoinPending, false, __ATOMIC_RELEASE);
        if (gLock) { lck_mtx_lock(gLock); gPendingCredValid = false; lck_mtx_unlock(gLock); }
      }
      memset(pass, 0, sizeof pass); memset(&a, 0, sizeof a);
      return r ? EINVAL : 0; }
    case kDisassociate: case kDeauth: log(6, "wifi-net: leave"); disconnect_user(); return 0;
    case kScanCacheClear: case kLocale: case kCountryCode: case kPowerSave: case kAuthType: case kCipherKey: return 0;
    case kVirtualIfState: {
      uint8_t vif[20] = {};
      if (rq.req_len == sizeof(vif) && rq.req_data) {
        if (copy_in(rq, vif, sizeof(vif))) return EFAULT;
      }
      log(6, "wifi-net: virtual-if-state (503) accepted len=%u val=%d", rq.req_len, rq.req_val);
      return 0;
    }
    case kEventFilter: {
      uint8_t ef[33] = {};
      if (rq.req_len != sizeof(ef) || !rq.req_data) return EINVAL;
      if (copy_in(rq, ef, sizeof(ef))) return EFAULT;
      unsigned bits = 0;
      for (unsigned i = 1; i < sizeof(ef); ++i) { uint8_t b = ef[i]; while (b) { b &= (uint8_t)(b - 1u); ++bits; } }
      log(6, "wifi-net: event filter (564) set enable=%u bits=%u", (unsigned)ef[0], bits);
      return 0;
    }
    case 545: case 571: case 572: {
      static unsigned seen545, seen571, seen572;
      unsigned *cnt = (type == 545) ? &seen545 : (type == 571) ? &seen571 : &seen572;
      if ((*cnt)++ < 6) {
        uint32_t w0 = 0, w1 = 0;
        if (rq.req_data && rq.req_len >= 4u) { uint8_t tmp[8] = {}; const uint32_t n = rq.req_len < 8u ? rq.req_len : 8u; if (!copy_in(rq, tmp, n)) { memcpy(&w0, tmp, 4); memcpy(&w1, tmp + 4, 4); } }
        log(6, "wifi-net: diag SET type=%d len=%u val=%d w=%x/%x", type, rq.req_len, rq.req_val, w0, w1);
      }
      return EOPNOTSUPP;
    }
    case 383: case 481: case 483: case 485: {
      // BootLog shows wifid/wifip2pd repeatedly sending these SET types; their exact
      // Apple80211 semantics are unknown. hakios.apple80211.c accepts the same numeric
      // types as no-ops. Keep one counter per type (first 32, then every 64th) so a
      // rare type cannot be hidden by a frequent one; this does not create a control
      // session or fix the ctl=0/0 / -107 path.
      static unsigned ignored383, ignored481, ignored483, ignored485;
      unsigned *count = &ignored383;
      if (type == 481) count = &ignored481;
      else if (type == 483) count = &ignored483;
      else if (type == 485) count = &ignored485;
      if (*count < 32 || (*count % 64) == 0)
        log(6, "wifi-net: ignoring unknown SET type %d len %u val %d (no-op, type_count=%u)",
            type, rq.req_len, rq.req_val, *count + 1);
      ++*count;
      return 0;
    }
    case 365: {
      // Seen once from wifid (set len 0 val 0); not in hakios.apple80211.c no-op list
      // and semantics unknown. Keep EOPNOTSUPP, but log it explicitly.
      static unsigned said365;
      if (said365++ < 8)
        log(6, "wifi-net: unknown SET type 365 len %u val %d rejected (EOPNOTSUPP)",
            rq.req_len, rq.req_val);
      return EOPNOTSUPP;
    }
    case kAbortScan: if (gCachedScan) thread_call_cancel(gCachedScan); on_scan_done(); return 0;
    default: return EOPNOTSUPP;
    }
  }
  switch (type) {
  case kPower: w[0] = 1; w[1] = 1; w[2] = gPower && st.state != NW_STA_OFF ? 1 : 0; return copy_out(rq, w, 24);
  case kState: return answer_value(rq, static_cast<uint32_t>(gPower ? map_state(st.state) : 0));
  case kOpMode: return answer_value(rq, 1);   // station
  case kAuthType: w[0] = 1; w[1] = 1; w[2] = gKeyed ? ((gAuthUpper & 0x1000u) ? 0x1000u : 0x10u) : 0; w[3] = 0; return copy_out(rq, w, 16);   // {version, lower: open system, upper: WPA3-SAE or WPA2 personal, extension}
  case kPowerSave: return answer_value(rq, 0);
  case kCardCaps: sheng_wifi_caps_fill(out.raw); return answer_bytes(rq, out.raw, SHENG_WIFI_CAPS_BYTES);   // WifiScan.h
  case kPhyMode: w[0] = 1; w[1] = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x80 | 0x100; w[2] = st.state == NW_STA_UP ? active_phy_mode(st) : 0; return copy_out(rq, w, 12);
  case kSsid: if (st.state < NW_STA_ASSOC) return ENOENT; return answer_bytes(rq, st.ssid, st.ssid_len);
  case kBssid: if (st.state < NW_STA_ASSOC) return ENOENT; return answer_bytes(rq, st.bssid, 6);
  case kChannel: if (st.state < NW_STA_AUTH) return ENOENT; w[0] = 1; fill_channel(*reinterpret_cast<channel *>(out.raw + 4), st.freq_mhz); return copy_out(rq, w, 16);
  case kRssiBounds: {
    uint32_t bounds[4] = { 1u, static_cast<uint32_t>(-100), 0u, static_cast<uint32_t>(-80) };
    return copy_out(rq, bounds, sizeof(bounds));
  }
  case kRssi: case kNoise: {   // {version, radios, unit (0: dBm), per chain[4], aggregate, extension per chain[4], its aggregate}
    if (type == kRssi && st.state != NW_STA_UP) return ENOENT;
    const uint32_t v = static_cast<uint32_t>(type == kRssi ? resolve_rssi(st) : -95);
    w[0] = 1; w[1] = 1; w[2] = 0; for (int i = 3; i < 13; i++) w[i] = v; return copy_out(rq, w, 13 * 4); }
  case kRate: return answer_value(rq, st.state == NW_STA_UP ? (st.tx_rate_100kbps ? st.tx_rate_100kbps / 10 : (st.freq_mhz >= 4900 ? 433u : 72u)) : 0);
  case kTxPower: return answer_value(rq, 15);
  case kDriverVersion: case kHardwareVersion: { const char *v = type == kDriverVersion ? "nativewifi 1" : "WCN7850"; strlcpy(reinterpret_cast<char *>(out.raw), v, 256); return copy_out(rq, out.raw, 256); }
  case kCountryCode: { char cc[3]; country(cc); return answer_bytes(rq, cc, 3); }   // the two letters and a NUL (the daemon asks with a 3-byte buffer)
  case kAssociateResult: return answer_value(rq, static_cast<uint32_t>(gAssocResult));
  case kSupportedChannels: case kHwSupportedChannels: {
    out.chans.version = 1; unsigned n = 0;
    static const uint16_t known[] = { 2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 5180, 5200, 5220, 5240, 5745, 5765, 5785, 5805, 5825 };
    for (uint16_t f : known) { fill_channel(*reinterpret_cast<channel *>(&out.chans.list[n]), f); out.chans.list[n].flags |= 0x80; n++; }
    out.chans.count = n; return copy_out(rq, &out.chans, sizeof out.chans); }
  case kScanResult: {
    // A held network that has not been heard for a minute is passed over (WifiScanPolicy.h).
    nw_bss_info b; const int count = nw_wifi_bss_count();
    do {
      if (gScanCursor >= static_cast<unsigned>(count) || nw_wifi_bss_get(static_cast<int>(gScanCursor), &b)) { gScanCursor = 0; return EIO; }   // after the last record
      gScanCursor++;
    } while (sheng_wifi_held_stale(b.age_ms));
    fill_result(out.res, b, rq.req_len);
    if (gResultsShown < 24) { ++gResultsShown; log(6, "wifi-net: scan result %u: %u MHz, %d dBm, %.*s", gScanCursor, b.freq_mhz, b.signal_dbm, b.ssid_len, reinterpret_cast<const char *>(b.ssid)); }
    return copy_out(rq, &out.res, sizeof out.res); }
  case kCurrentNetwork: {
    if (st.state < NW_STA_ASSOC) return ENOENT;
    nw_bss_info b; const int count = nw_wifi_bss_count();
    for (int i = 0; i < count; i++) if (!nw_wifi_bss_get(i, &b) && !memcmp(b.bssid, st.bssid, 6)) {
      fill_result(out.res, b, rq.req_len); out.res.rssi = st.signal_dbm;
      out.res.snr = st.signal_dbm > -95 && st.signal_dbm < 0 ? st.signal_dbm + 95 : 0;
      return copy_out(rq, &out.res, sizeof out.res);
    }
    return ENOENT; }
  default: return EOPNOTSUPP;
  }
}

// if_ioctl's interface argument for a request whose data is a kernel buffer (wifi_kernel_request).
static const ifnet_t kKernelRequest = reinterpret_cast<ifnet_t>(static_cast<uintptr_t>(1));
errno_t if_ioctl(ifnet_t ifp, unsigned long cmd, void *data) {
  if (cmd == SIOCGA80211 || cmd == SIOCSA80211 || cmd == SIOCGIFMEDIA) note_wifid_caller();
  switch (cmd) {
  case SIOCGA80211: case SIOCSA80211: {
    apple80211req *rq = static_cast<apple80211req *>(data);
    if (ifp != kKernelRequest) rq->req_kernel = 0;   // the caller of an ioctl owns those bytes
    const uint32_t len = rq->req_len; const int32_t val = rq->req_val;
    const int type = rq->req_type;
    static uint32_t reqSeq;
    static uint64_t lastReqDoneMs;
    const uint32_t seq = __atomic_add_fetch(&reqSeq, 1u, __ATOMIC_RELAXED);
    const uint64_t t0 = continuous_ms();
    const uint64_t prevDone = __atomic_load_n(&lastReqDoneMs, __ATOMIC_RELAXED);
    const uint64_t gapMs = (prevDone && t0 >= prevDone) ? (t0 - prevDone) : 0ULL;
    const bool isGap = (gapMs >= 5000ULL);
    if (seq <= 30u || isGap) {
      char pn[32] = {}; int pid = proc_selfpid(); proc_name(pid, pn, sizeof pn);
      log(6, "wifi-net: enter #%u [%s:%d]: %s type %d %s len %u val %d gap %llums",
          seq, pn[0] ? pn : "?", pid, ifp == kKernelRequest ? "uc" : "ioctl",
          type, cmd == SIOCSA80211 ? "set" : "get", len, val,
          static_cast<unsigned long long>(gapMs));
    }
    int e = apple80211(cmd == SIOCSA80211, *rq);
    const uint64_t t1 = continuous_ms();
    const uint64_t dtMs = (t1 >= t0) ? (t1 - t0) : 0ULL;
    __atomic_store_n(&lastReqDoneMs, t1, __ATOMIC_RELAXED);
    // every request with its answer, for the first few hundred; then a type's first one only
    static unsigned shown; const bool first = type >= 0 && type < 256 && !(gLogged[type / 32] & (1u << (type % 32)));
    if (type >= 0 && type < 256) gLogged[type / 32] |= 1u << (type % 32);
    const bool joinState = type == kAssociate || type == kAssociateResult || type == kAuthType || type == kState || type == kDisassociate;
    if (joinState) {
      nw_wifi_status current; visible_status(current);
      log(6, "wifi-net: state op %d %c ret %d sta %u pending %u res %d rssi %d", type,
          cmd == SIOCSA80211 ? 'S' : 'G', e, current.state,
          __atomic_load_n(&gJoinPending, __ATOMIC_ACQUIRE), gAssocResult, current.signal_dbm);
    }
    // (uc: through the interface's user client, which hands the caller this result; ioctl: the caller sees -1 and errno)
    static unsigned curNetMiss; const bool noisyMiss = (type == kCurrentNetwork && e == ENOENT && ++curNetMiss > 3);
    const bool isSlow = (dtMs >= 50ULL);
    if ((!noisyMiss && (shown < 300 || first || joinState)) || isSlow || isGap) {
      ++shown; char pn[32] = {}; int pid = proc_selfpid(); proc_name(pid, pn, sizeof pn);
      log(6, "wifi-net: request %u [%s:%d]: %s type %d %s len %u val %d -> %d (len %u val %d) dt=%llums gap=%llums",
          shown, pn[0] ? pn : "?", pid, ifp == kKernelRequest ? "uc" : "ioctl",
          type, cmd == SIOCSA80211 ? "set" : "get", len, val, e, rq->req_len, rq->req_val,
          static_cast<unsigned long long>(dtMs), static_cast<unsigned long long>(gapMs));
    }
    return e;
  }
  case SIOCGIFMEDIA: {
    struct ifmediareq *m = static_cast<struct ifmediareq *>(data);
    nw_wifi_status st; visible_status(st);
    // the framework lists wireless interfaces by this media type
    m->ifm_current = IFM_IEEE80211 | IFM_AUTO; m->ifm_mask = 0; m->ifm_status = IFM_AVALID | (st.state == NW_STA_UP ? IFM_ACTIVE : 0);
    m->ifm_active = IFM_IEEE80211 | IFM_AUTO; m->ifm_count = 1;
    { static unsigned ms; if (ms++ < 20) { char pn[32] = {}; int pid = proc_selfpid(); proc_name(pid, pn, sizeof pn); log(6, "wifi-net: SIOCGIFMEDIA #%u [%s:%d] status=0x%x", ms, pn[0] ? pn : "?", pid, m->ifm_status); } }
    return 0;
  }
  case SIOCSIFFLAGS: case SIOCSIFMTU: case SIOCADDMULTI: case SIOCDELMULTI: case SIOCSIFADDR: case SIOCSIFMEDIA: return 0;
  default: { static unsigned said; if (said++ < 16) log(6, "wifi-net: interface request %lx not handled", cmd); return EOPNOTSUPP; }
  }
}

// ---- registry entries (see the top of the file in the build: the classes are registered late) ----
}  // namespace
#if !SHENG_WIFI_ETHERNET

class IO80211Controller : public IOService { OSDeclareDefaultStructors(IO80211Controller); };
OSDefineMetaClassAndStructors(IO80211Controller, IOService);
class IONetworkInterface : public IOService { OSDeclareDefaultStructors(IONetworkInterface); };
OSDefineMetaClassAndStructors(IONetworkInterface, IOService);
// The system's network configuration and wireless daemon tell a wireless interface by its class name.
class IO80211Interface : public IONetworkInterface {
  OSDeclareDefaultStructors(IO80211Interface);
 public:
  IOReturn newUserClient(task_t, void *, UInt32 type, OSDictionary *, IOUserClient **) APPLE_KEXT_OVERRIDE {
    static unsigned said; if (said++ < 8) { char pn[32] = {}; int pid = proc_selfpid(); proc_name(pid, pn, sizeof pn); log(6, "wifi-net: IO80211Interface::newUserClient type %u [%s:%d]: none offered", static_cast<unsigned>(type), pn[0] ? pn : "?", pid); }
    return kIOReturnUnsupported;
  }
};
OSDefineMetaClassAndStructors(IO80211Interface, IONetworkInterface);

// The network configuration's interface namer waits for a service of this class, opens it and only then publishes that IOKit is quiet;
// everything that lists interfaces (the wireless daemon among them) waits for that. Interfaces here are named when they are made, so the
// commands it sends (as properties of its connection) are only logged.
class IONetworkStackUserClient : public IOUserClient {
  OSDeclareDefaultStructors(IONetworkStackUserClient);
 public:
  IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE {
    static unsigned said;
    if (said++ < 16) {
      char text[200] = "?";
      if (OSSerialize *s = OSSerialize::withCapacity(512)) { if (properties && properties->serialize(s)) strlcpy(text, s->text(), sizeof text); s->release(); }
      log(6, "wifi-net: network stack command %s", text);
    }
    return kIOReturnSuccess;
  }
  IOReturn clientClose() APPLE_KEXT_OVERRIDE { terminate(); return kIOReturnSuccess; }
};
OSDefineMetaClassAndStructors(IONetworkStackUserClient, IOUserClient);
class IONetworkStack : public IOService {
  OSDeclareDefaultStructors(IONetworkStack);
 public:
  IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *, IOUserClient **handler) APPLE_KEXT_OVERRIDE {
    IONetworkStackUserClient *client = OSTypeAlloc(IONetworkStackUserClient);
    if (!client || !client->initWithTask(task, security, type)) { OSSafeReleaseNULL(client); return kIOReturnNoMemory; }
    if (!client->attach(this)) { client->release(); return kIOReturnError; }
    if (!client->start(this)) { client->detach(this); client->release(); return kIOReturnError; }
    { char pn[32] = {}; int pid = proc_selfpid(); proc_name(pid, pn, sizeof pn); log(6, "wifi-net: the network stack was opened (type %u) [%s:%d]", static_cast<unsigned>(type), pn[0] ? pn : "?", pid); }
    *handler = client; return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(IONetworkStack, IOService);

namespace {

uint32_t gWifiMetaState; // 0=unregistered, 1=in-progress, 2=ready, 3=failed

bool register_wifi_metaclasses() {
  uint32_t expected = 0u;
  if (!__atomic_compare_exchange_n(&gWifiMetaState, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    return expected == 2u;
  }
  void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
  if (!handle) {
    log(3, "wifi-net: OSMetaClass::preModLoad failed");
    __atomic_store_n(&gWifiMetaState, 0u, __ATOMIC_RELEASE);
    return false;
  }
  wifi_net_static_init();
  OSReturn rc = OSMetaClass::postModLoad(handle);
  if (rc != kOSReturnSuccess) {
    log(3, "wifi-net: OSMetaClass::postModLoad failed: %d", static_cast<int>(rc));
    __atomic_store_n(&gWifiMetaState, 3u, __ATOMIC_RELEASE);
    return false;
  }
  __atomic_store_n(&gWifiMetaState, 2u, __ATOMIC_RELEASE);
  return true;
}

IOService *publish(IOService *service, IOService *provider, const char *name) {
  if (!service || !service->attach(provider)) { OSSafeReleaseNULL(service); return nullptr; }
  service->setName(name);
  if (!service->start(provider)) { service->detach(provider); service->release(); return nullptr; }
  service->registerService();
  return service;
}
void publish_registry(const char *ifname) {
  if (!register_wifi_metaclasses()) {
    log(3, "wifi-net: skipping registry publish without registered metaclasses");
    return;
  }
  IOService *platform = IOService::getPlatform();
  if (IONetworkStack *stack = OSTypeAlloc(IONetworkStack)) {
    if (!stack->init() || !publish(stack, platform, "IONetworkStack")) log(3, "wifi-net: the network stack service did not start"); else stack->release(); }
  IO80211Controller *controller = OSTypeAlloc(IO80211Controller);
  IO80211Interface *wlan = OSTypeAlloc(IO80211Interface);
  if (!platform || !controller || !wlan || !controller->init() || !wlan->init()) { OSSafeReleaseNULL(controller); OSSafeReleaseNULL(wlan); log(3, "wifi-net: registry objects not made"); return; }
  if (OSData *mac = OSData::withBytes(gMac, 6)) { controller->setProperty("IOMACAddress", mac); mac->release(); }
  controller->setProperty("IOBuiltin", true);
  controller = static_cast<IO80211Controller *>(publish(controller, platform, "ShengWLANController"));
  if (!controller) { wlan->release(); log(3, "wifi-net: the controller did not start"); return; }
  wlan->setProperty("IOInterfaceName", ifname); wlan->setProperty("BSD Name", ifname); wlan->setProperty("IOInterfaceNamePrefix", "en");
  if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(IFT_ETHER), 32)) { wlan->setProperty("IOInterfaceType", n); n->release(); }
  if (OSNumber *n = OSNumber::withNumber(0ULL, 32)) { wlan->setProperty("IOInterfaceUnit", n); n->release(); }
  wlan->setProperty("IOBuiltin", true); wlan->setProperty("IOPrimaryInterface", true); wlan->setProperty("IO80211InterfaceRole", "Infrastructure");
  if (!publish(wlan, controller, "ShengWLAN")) log(3, "wifi-net: the interface service did not start"); else { log(6, "wifi-net: publish_registry(%s) ok ctrl=%p wlan=%p", ifname, controller, wlan); wlan->release(); }
  controller->release();
}

}  // namespace
#endif  // !SHENG_WIFI_ETHERNET
namespace {

// en0's IPv4 addresses and packet counts, for the log.
void log_traffic() {
  if (!gIf) return;
  char text[64] = "none"; ifaddr_t *list = nullptr;
  if (!ifnet_get_address_list_family(gIf, &list, AF_INET) && list) {
    if (list[0]) { struct sockaddr_in a; memset(&a, 0, sizeof a);
      if (!ifaddr_address(list[0], reinterpret_cast<struct sockaddr *>(&a), sizeof a)) { const uint8_t *b = reinterpret_cast<const uint8_t *>(&a.sin_addr); snprintf(text, sizeof text, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]); } }
    ifnet_free_address_list(list); }
  struct ifnet_stats_param stats; memset(&stats, 0, sizeof stats); ifnet_stat(gIf, &stats);
  char tx[160]; nw_wifi_tx_reasons(tx, sizeof tx);
  log(6, "wifi-net: en0 address %s, packets in %llu out %llu; frames to the stack %u, refused %u (last %d)", text, static_cast<unsigned long long>(stats.packets_in),
      static_cast<unsigned long long>(stats.packets_out), gRxFrames, gRxErrors, gRxLastError);
  log(6, "wifi-net: tx %s", tx);
  log(6, "wifi-net: in arp %u ip4 %u dhcp %u ip6 %u other %u", gKindsIn.arp, gKindsIn.ip4, gKindsIn.dhcp, gKindsIn.ip6, gKindsIn.other);
  log(6, "wifi-net: out arp %u ip4 %u dhcp %u ip6 %u other %u", gKindsOut.arp, gKindsOut.ip4, gKindsOut.dhcp, gKindsOut.ip6, gKindsOut.other);
  log(6, "wifi-net: input stalls %u, kicks %u, cleared after a kick %u, longest %u s", gStall.count, gStall.kicks, gStall.cleared, gStall.longest);
  log(6, "wifi-net: rx no buffer %u, chained %u, longest frame %u; tx refused %u", gRxNoBuffer, gRxChains, gRxLongest, gTxRefused);
  log(6, "wifi-net: rx batches %u largest %u", gRxBatches, gRxLargestBatch);
  log(6, "wifi-net: batch 1:%u 2:%u 4:%u 8:%u 16:%u 32:%u 64:%u", gRxBatchSizes[0], gRxBatchSizes[1], gRxBatchSizes[2], gRxBatchSizes[3],
      gRxBatchSizes[4], gRxBatchSizes[5], gRxBatchSizes[6]);
  if (gRxProfile) {
    // Of the WiFi thread's time (WifiProbe's "worker ... active-permille"): what this side of a received frame takes.
    uint64_t alloc = 0, copy = 0, input = 0;
    absolutetime_to_nanoseconds(gRxTime.alloc, &alloc); absolutetime_to_nanoseconds(gRxTime.copy, &copy); absolutetime_to_nanoseconds(gRxTime.input, &input);
    log(6, "wifi-net: rx time ms: buffers %llu copy %llu input %llu", static_cast<unsigned long long>(alloc / 1000000),
        static_cast<unsigned long long>(copy / 1000000), static_cast<unsigned long long>(input / 1000000));
    log(6, "wifi-net: tcp segments in order %u, ahead of a gap %u, late %u", gTcp.inOrder, gTcp.ahead, gTcp.late);
    log(6, "wifi-net: tcp gaps closed after <2ms %u <10ms %u <50ms %u <150ms %u more %u", gTcp.closed[0], gTcp.closed[1], gTcp.closed[2],
        gTcp.closed[3], gTcp.closed[4]);
    // Where the interface's input thread stands at this moment (its frames are those of its last switch away from a processor).
    char where[240];
    if (!boot_kthread_report("dlil_input_en0", where, sizeof where))
      for (size_t at = 0, n = strlen(where); at < n; at += 80) log(6, "wifi-net: input at %u: %.80s", static_cast<unsigned>(at / 80), where + at);
  }
  nw_buffer_stats buffers{}; nw_wifi_buffer_stats_get(&buffers);
  log(6, "wifi-net: buffers live %llu peak %llu dma-alloc %llu failed %llu",
      static_cast<unsigned long long>(buffers.live_dma), static_cast<unsigned long long>(buffers.peak_dma),
      static_cast<unsigned long long>(buffers.dma_allocations), static_cast<unsigned long long>(buffers.allocation_failures));
  log(6, "wifi-net: buffers clones %llu cow %llu expand %llu copied-bytes %llu",
      static_cast<unsigned long long>(buffers.clones), static_cast<unsigned long long>(buffers.cow),
      static_cast<unsigned long long>(buffers.expansions), static_cast<unsigned long long>(buffers.copied_bytes));
  log(6, "wifi-net: dma pool hits %llu misses %llu cached %llu bytes in %llu blocks",
      static_cast<unsigned long long>(buffers.pool_hits), static_cast<unsigned long long>(buffers.pool_misses),
      static_cast<unsigned long long>(buffers.pool_cached_bytes), static_cast<unsigned long long>(buffers.pool_cached_blocks));
  log(6, "wifi-net: rx bulk allocations %u pressure retries %u", gRxBulkAllocations, gRxAllocRetries);
}

// The interface's input thread made runnable and then never run while frames kept coming (i468: from 231 s on, a priority 81 thread with no
// stack, so the DHCP answers never reached the client and the lease was lost). Checked every second: on a stall where that thread is, and
// every processor asked to check its ASTs again, which is what a preemption signal that never arrived would have done.
void check_input() {
  static uint64_t lastIn; static uint32_t lastFrames; static unsigned stalled;
  struct ifnet_stats_param stats; memset(&stats, 0, sizeof stats); ifnet_stat(gIf, &stats);
  const bool moving = stats.packets_in != lastIn, offered = gRxFrames != lastFrames;
  lastIn = stats.packets_in; lastFrames = gRxFrames;
  if (moving) {
    if (stalled) { if (gStall.kicked) gStall.cleared++; log(6, "wifi-net: input moves again after %u s%s", stalled, gStall.kicked ? " and a kick" : ""); }
    stalled = 0; gStall.kicked = false; return;
  }
  if (!offered) return;   // nothing new handed over: an idle link, not a stall
  if (++stalled > gStall.longest) gStall.longest = stalled;
  if (stalled == 1) gStall.count++;
  if (stalled > 3) return;   // reported and kicked twice; the per-ten-seconds line keeps the counts
  char where[240];
  if (boot_kthread_report("dlil_input_en0", where, sizeof where)) log(6, "wifi-net: input thread not found");
  else for (size_t at = 0, n = strlen(where); at < n; at += 90) log(6, "wifi-net: input thread %u: %.90s", static_cast<unsigned>(at / 90), where + at);
  if (stalled < 2) return;   // one quiet second can be a slow thread
  char cpus[240]; const unsigned sent = boot_cpu_kick(cpus, sizeof cpus); gStall.kicks++; gStall.kicked = true;
  for (size_t at = 0, n = strlen(cpus); at < n; at += 90) log(6, "wifi-net: kick %u (%u sent) %u: %.90s", gStall.kicks, sent, static_cast<unsigned>(at / 90), cpus + at);
}

// IOKit's busy services: the network configuration waits for IOKit to be quiet before it names interfaces, and the wireless daemon waits
// for that. Logged each round until the registry is quiet once; leaves first (a busy service whose children are all quiet).
void log_busy() {
  static bool quietSeen; if (quietSeen) return;
  IOService *root = IOService::getServiceRoot(); if (!root) return;
  const UInt32 busy = root->getBusyState();
  if (!busy) { quietSeen = true; log(6, "wifi-net: IOKit is quiet"); return; }
  char line[110]; int at = snprintf(line, sizeof line, "wifi-net: IOKit busy %u:", static_cast<unsigned>(busy)); unsigned shown = 0;
  if (IORegistryIterator *it = IORegistryIterator::iterateOver(gIOServicePlane, kIORegistryIterateRecursively)) {
    while (OSObject *o = it->getNextObject()) {
      IOService *svc = OSDynamicCast(IOService, o); if (!svc || !svc->getBusyState()) continue;
      bool busyChild = false;
      if (OSIterator *ch = svc->getChildIterator(gIOServicePlane)) { while (OSObject *c = ch->getNextObject()) { IOService *cs = OSDynamicCast(IOService, c); if (cs && cs->getBusyState()) { busyChild = true; break; } } ch->release(); }
      if (busyChild) continue;
      if (at < static_cast<int>(sizeof line) - 2) at += snprintf(line + at, sizeof line - at, " %s(%s)", svc->getName(), svc->getMetaClass()->getClassName());
      if (++shown >= 6) break;
    }
    it->release();
  }
  log(6, "%s", line);
}

// While joined, every 10 s: the address, the packet counts and the kinds of traffic (whoever made the join).
void trafficLog(void *, wait_result_t) {
  thread_set_thread_name(current_thread(), "peridot-wifi-txlog");
  uint32_t diagnostics = 0; PE_parse_boot_argn("log-wifi", &diagnostics, sizeof diagnostics);
  for (unsigned second = 1;; ++second) {
    IOSleep(1000); nw_wifi_status st; nw_wifi_status_get(&st);
    age_rx_spares();
#if SHENG_WIFI_ETHERNET
    if (!gIf) { gIf = sheng_ethernet_ifnet(); if (!gIf) continue; }
#endif
    if (diagnostics && second % 10 == 0) {
      nw_control_stats control{}; nw_wifi_control_stats_get(&control);
      log(6, "wifi-net: control session %llu opened %llu closed %llu", static_cast<unsigned long long>(control.active_session),
          static_cast<unsigned long long>(control.connections), static_cast<unsigned long long>(control.disconnections));
      log(6, "wifi-net: control rx %u tx %u accepted %llu dispatched %llu last %u status %u", control.rx_items, control.tx_items,
          static_cast<unsigned long long>(control.accepted), static_cast<unsigned long long>(control.dispatched), control.last_operation, control.last_status);
    }
    if (st.state != NW_STA_UP) continue;
    const uint64_t nowMs = continuous_ms();
    if (__atomic_load_n(&gLinkRefreshPending, __ATOMIC_ACQUIRE) && nowMs >= gLinkRefreshAtMs) {
      __atomic_store_n(&gLinkRefreshPending, false, __ATOMIC_RELEASE);
      if (gLinkRefreshFull) {
        gLinkRefreshFull = false;
        post_event(kEvSsidChanged, nullptr, 0);
        post_event(kEvBssidChanged, nullptr, 0);
      }
      post_link_quality(st);
      post_rssi_event(st);
      gRssiRefreshAtMs = nowMs + 5500ULL;
      __atomic_store_n(&gRssiRefreshLeft, 1u, __ATOMIC_RELEASE);
    } else {
      const uint32_t left = __atomic_load_n(&gRssiRefreshLeft, __ATOMIC_ACQUIRE);
      if (left > 0u && nowMs >= gRssiRefreshAtMs) {
        post_rssi_event(st);
        if (left > 1u) {
          gRssiRefreshAtMs = nowMs + 5000ULL;
          __atomic_store_n(&gRssiRefreshLeft, left - 1u, __ATOMIC_RELEASE);
        } else {
          __atomic_store_n(&gRssiRefreshLeft, 0u, __ATOMIC_RELEASE);
        }
      } else if (second % 10 == 0 && st.signal_dbm < 0 && st.signal_dbm > -120) {
        int32_t diff = st.signal_dbm - gLastLinkEventRssi;
        if (diff < 0) diff = -diff;
        if (diff >= 5 || (second % 30 == 0)) post_rssi_event(st);
      }
    }
    check_input(); if (second % 10 == 0) log_traffic();
  }
}

// Unattended testing: when the firmware container holds a file named join.txt (the network name on the first line, the key on the second) the
// board joins that network by itself once a scan has found it, with the call the wireless daemon's join makes. Without the file nothing happens.
void autoJoin(void *, wait_result_t) {
  thread_set_thread_name(current_thread(), "peridot-wifi-autojoin");
  char ssid[33] = {}, psk[65] = {};
  const uint8_t *file = nullptr; size_t length = 0;
  if (sheng_wifi_file("join.txt", &file, &length) || !file || !length) { thread_terminate(current_thread()); return; }
  { size_t i = 0, o = 0; while (i < length && file[i] != '\n' && o < 32) ssid[o++] = static_cast<char>(file[i++]);
    while (i < length && file[i] != '\n') ++i; ++i; o = 0;
    while (i < length && file[i] != '\n' && o < 64) psk[o++] = static_cast<char>(file[i++]); }
  const bool hasPsk = psk[0] != 0; const size_t sl = strlen(ssid), pl = strlen(psk);
  uint32_t mode = 0; PE_parse_boot_argn("wifi-aj", &mode, sizeof mode);
  const bool keep = mode == 2;
  gKeepJoin = keep;
  log(6, "wifi-net: auto join of a network with a %zu byte name and a %zu byte key", sl, pl);
  for (unsigned round = 0; round < 40; ++round) {
    IOSleep(3000);
    log_busy();
    // wifi-aj=2 keeps joining beside the wireless daemon: an unattended run needs the network before that daemon can join one.
    if (gUserJoin && !keep) { log(6, "wifi-net: auto join stops: the wireless daemon took over"); break; }
    nw_wifi_status st; nw_wifi_status_get(&st);
    if (st.state == NW_STA_UP) continue;   // the traffic thread logs the address and the packets
    if (st.state >= NW_STA_AUTH) continue;
    bool found = false; nw_bss_info b;
    for (int i = 0, n = nw_wifi_bss_count(); i < n; ++i)
      if (!nw_wifi_bss_get(i, &b) && b.ssid_len == sl && !memcmp(b.ssid, ssid, sl)) { found = true; break; }
    log(6, "wifi-net: auto join round %u: %d networks seen, wanted one %s", round, nw_wifi_bss_count(), found ? "found" : "not found");
    if (found) { gKeyed = hasPsk; gAuthUpper = 0; const int r = nw_wifi_connect(reinterpret_cast<const uint8_t *>(ssid), sl, nullptr, hasPsk ? psk : nullptr, hasPsk ? pl : 0); log(6, "wifi-net: auto join requested: %d", r); }
    else nw_wifi_scan(nullptr, 0);
  }
  memset(psk, 0, sizeof psk);
  thread_terminate(current_thread());
}

// PERIDOT_F228_WIFI_PERSIST: Dedicated kernel thread for saving verified credentials to OwnerData
// (/private/var/ngpu/wifi-autoconnect.dat) and automatically reconnecting on boot / link drop.
void persistWifiThread(void *, wait_result_t) {
  thread_set_thread_name(current_thread(), "peridot-wifi-persist");
  WifiPersistMultiState *ms = static_cast<WifiPersistMultiState *>(IOMallocData(sizeof(WifiPersistMultiState)));
  if (!ms) {
    log(3, "wifi-net: failed to allocate multi-profile persist state");
    return;
  }
  memset(ms, 0, sizeof(*ms));
  lck_mtx_lock(gLock);
  gMultiPersist = ms;
  lck_mtx_unlock(gLock);

  // Wait briefly for OwnerData /private/var/ngpu to be mounted and try loading saved profiles.
  bool loaded = false;
  for (unsigned tries = 0; tries < 20 && !loaded; ++tries) {
    size_t got = 0;
    memset(&ms->io, 0, sizeof(ms->io));
    int rc = peridot_wifi_persist_load(&ms->io, sizeof(ms->io), &got);
    if (rc == 0 && wifi_persist_table_valid(ms->io, got)) {
      lck_mtx_lock(gLock);
      ms->saved = ms->io;
      gCachedCred = ms->saved.entries[0];
      gCachedCredValid = true;
      gPersistLastRc = 0;
      lck_mtx_unlock(gLock);
      loaded = true;
      log(6, "wifi-net: loaded %u persisted auto-connect profiles (mru ssid_len=%u)",
          ms->io.count, ms->io.entries[0].ssid_len);
      break;
    }
    if (rc == 0 && got == sizeof(WifiPersistRecord)) {
      WifiPersistRecord legacy{};
      memcpy(&legacy, &ms->io, sizeof legacy);
      if (wifi_persist_valid(legacy)) {
        lck_mtx_lock(gLock);
        wifi_persist_upsert_locked(ms, legacy);
        gPersistLastRc = 0;
        lck_mtx_unlock(gLock);
        loaded = true;
        log(6, "wifi-net: migrated legacy v1 persisted profile (ssid_len=%u) to multi-profile table", legacy.ssid_len);
        memset(&legacy, 0, sizeof legacy);
        break;
      }
    }
    if (rc == ENOENT) {
      gPersistLastRc = static_cast<uint32_t>(rc);
      if (tries >= 5) break;
    }
    IOSleep(500);
  }
  memset(&ms->io, 0, sizeof(ms->io));

  // Wait for unixnu-wpa_supplicant control session + brief head-start for native wifid auto-join.
  const uint64_t startMs = continuous_ms();
  uint64_t nextScanMs = 0;
  unsigned scanSeq = 0;
  bool lastStateUp = false;
  uint32_t lastLostIdxPlus1 = 0;

  for (;;) {
    // 1. Service any pending credential save immediately (always in thread context).
    if (__atomic_exchange_n(&gPersistOp, 0u, __ATOMIC_ACQ_REL) == 1u) {
      WifiPersistRecord toSave{};
      lck_mtx_lock(gLock);
      toSave = gSaveCred;
      lck_mtx_unlock(gLock);
      if (wifi_persist_valid(toSave)) {
        lck_mtx_lock(gLock);
        wifi_persist_upsert_locked(ms, toSave);
        ms->io = ms->saved;
        lck_mtx_unlock(gLock);
        const size_t saveBytes = 16u + static_cast<size_t>(ms->io.count) * sizeof(WifiPersistRecord);
        int rc = peridot_wifi_persist_save(&ms->io, saveBytes);
        lck_mtx_lock(gLock);
        gPersistLastRc = static_cast<uint32_t>(rc);
        if (rc == 0) ++gPersistSaves;
        lck_mtx_unlock(gLock);
        log(6, "wifi-net: persisted multi-profile table (count=%u ssid_len=%u keyed=%u auth=0x%x freq=%u rc=%d)",
            ms->io.count, toSave.ssid_len, toSave.keyed, toSave.auth_upper, toSave.freq_mhz, rc);
        memset(&ms->io, 0, sizeof(ms->io));
      }
      memset(&toSave, 0, sizeof toSave);
    }

    IOSleep(lastStateUp ? 1000 : 500);

    if (!gPersistEnabled || gKeepJoin) continue;

    uint64_t retryAfter[kMaxWifiProfiles];
    uint64_t userPauseUntil = 0ULL;
    lck_mtx_lock(gLock);
    ms->io = ms->saved;
    userPauseUntil = ms->userPauseUntilMs;
    for (uint32_t i = 0; i < kMaxWifiProfiles; ++i) retryAfter[i] = ms->retryAfterMs[i];
    lck_mtx_unlock(gLock);
    if (ms->io.count == 0u || ms->io.count > kMaxWifiProfiles) {
      memset(&ms->io, 0, sizeof(ms->io));
      continue;
    }

    if (!gPower || gUserDisabledRadio || gUserExplicitLeave) {
      memset(&ms->io, 0, sizeof(ms->io));
      continue;
    }

    const uint64_t now = continuous_ms();
    // Wait until wifid has attached to en0 (+2.5s so its PF_SYSTEM KEV_IEEE80211 listener is live
    // before auto-join fires kEvSsidChanged/kEvBssidChanged/kEvLinkChanged), with a 25s safety cap.
    const uint64_t wifidMs = __atomic_load_n(&gWifidSeenMs, __ATOMIC_ACQUIRE);
    const bool wifidReady = (wifidMs != 0 && now >= wifidMs + 2500ULL) || (now >= startMs + 25000ULL);
    if (!wifidReady) {
      memset(&ms->io, 0, sizeof(ms->io));
      continue;
    }
    // Wait for unixnu-wpa_supplicant control session before requesting scan/join.
    nw_control_stats cs{};
    nw_wifi_control_stats_get(&cs);
    if (cs.active_session == 0) {
      memset(&ms->io, 0, sizeof(ms->io));
      continue;
    }

    nw_wifi_status st{};
    nw_wifi_status_get(&st);
    if (st.state == NW_STA_UP) {
      lastStateUp = true;
      lastLostIdxPlus1 = 0u;
      ms->joiningSinceMs = 0ULL;
      lck_mtx_lock(gLock);
      for (uint32_t i = 0; i < kMaxWifiProfiles; ++i) { ms->consecFails[i] = 0u; ms->retryAfterMs[i] = 0ULL; }
      lck_mtx_unlock(gLock);
      memset(&ms->io, 0, sizeof(ms->io));
      continue;
    }
    lastStateUp = false;

    // PERIDOT_F338_MANUAL_YIELD: While a manual kAssociate join is in flight (ath11k
    // deauth mgmt flush can take ~15s before connecting to the new AP), yield completely:
    // never fire the stale-state watchdog, never disconnect, and never steal with auto-join.
    if (__atomic_load_n(&gJoinPending, __ATOMIC_ACQUIRE) || (userPauseUntil != 0ULL && now < userPauseUntil)) {
      ms->joiningSinceMs = 0ULL;
      memset(&ms->io, 0, sizeof(ms->io));
      continue;
    }

    // PERIDOT_F337_FAST_FAILOVER: On involuntary link drop with >1 saved profiles:
    // 1. Deprioritize the dropped AP for 45s (so stale 60s BSS cache does not pull us back to dead AP).
    // 2. Abort supplicant's internal retry and wait >=300ms so the 1-slot DISCONNECT completes cleanly.
    // 3. Kick an immediate targeted scan of saved frequencies (~0.4s) so alternate APs have fresh BSS
    //    entries (preventing stale-cache SAE Confirm timeout on the first failover attempt).
    const uint64_t lostMs = __atomic_load_n(&gPersistLinkLostMs, __ATOMIC_ACQUIRE);
    if (lostMs != 0ULL && lostMs != ms->lastLinkLostSeenMs) {
      ms->lastLinkLostSeenMs = lostMs;
      scanSeq = 0u;
      nextScanMs = 0ULL;
      if (ms->io.count > 1u && !__atomic_load_n(&gJoinPending, __ATOMIC_ACQUIRE)) {
        uint32_t lostIdx = 0u;
        lck_mtx_lock(gLock);
        if (ms->lastUpSlotPlus1 >= 1u && ms->lastUpSlotPlus1 <= ms->saved.count) {
          lostIdx = ms->lastUpSlotPlus1 - 1u;
        }
        if (lostIdx < ms->saved.count) {
          ms->retryAfterMs[lostIdx] = now + 45000ULL;
          retryAfter[lostIdx] = ms->retryAfterMs[lostIdx];
        }
        gAutoJoinInFlight = false;
        gAutoJoinSlotPlus1 = 0u;
        lck_mtx_unlock(gLock);
        lastLostIdxPlus1 = lostIdx + 1u;
        const uint32_t prevState = st.state;
        nw_wifi_disconnect();
        sheng_wifi_wake();
        // Always allow >=300ms so wpa_supplicant consumes the 1-slot DISCONNECT even when state==IDLE.
        IOSleep(300);
        for (unsigned w = 300u; w < 1500u; w += 50u) {
          nw_wifi_status_get(&st);
          if (st.state < NW_STA_AUTH) break;
          IOSleep(50);
        }
        ms->joiningSinceMs = 0ULL;
        // Fast targeted refresh of saved channels so alternate APs are immediately fresh in BSS cache.
        uint32_t savedFreqs[kMaxWifiProfiles];
        uint32_t nSaved = 0;
        for (uint32_t i = 0; i < ms->io.count; ++i) {
          const uint32_t f = ms->io.entries[i].freq_mhz;
          if (f < 2400u || f > 7125u) continue;
          bool dup = false;
          for (uint32_t j = 0; j < nSaved; ++j) if (savedFreqs[j] == f) { dup = true; break; }
          if (!dup) savedFreqs[nSaved++] = f;
        }
        int sr = -1;
        if (nSaved > 0u && st.state < NW_STA_AUTH && !__atomic_load_n(&gScanning, __ATOMIC_ACQUIRE)) {
          __atomic_store_n(&gScanning, 1u, __ATOMIC_RELEASE);
          sr = nw_wifi_scan_frequencies(nullptr, 0, savedFreqs, nSaved);
          if (sr == 0) {
            sheng_wifi_wake();
            nextScanMs = continuous_ms() + 4000ULL;
            scanSeq = 1u;
          } else {
            __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE);
          }
        }
        log(6, "wifi-net: link lost failover: backoff slot %u/%u (45s), state %u -> %u, fast_scan(%u)=%d",
            lostIdx + 1u, ms->io.count, prevState, st.state, nSaved, sr);
        memset(&ms->io, 0, sizeof(ms->io));
        continue;
      }
    }

    if (st.state == NW_STA_OFF) {
      ms->joiningSinceMs = 0ULL;
      memset(&ms->io, 0, sizeof(ms->io));
      continue;
    }

    // Watchdog: if wpa_supplicant gets wedged in NW_STA_AUTH (auth timeout -> 3.5s) or
    // NW_STA_ASSOC..NW_STA_KEYS (6s), force disconnect so failover & scan resume promptly.
    if (st.state >= NW_STA_AUTH) {
      if (ms->joiningSinceMs == 0ULL) ms->joiningSinceMs = now;
      const uint64_t staleLimitMs = (st.state == NW_STA_AUTH) ? 3500ULL : 6000ULL;
      if (now < ms->joiningSinceMs + staleLimitMs) {
        memset(&ms->io, 0, sizeof(ms->io));
        continue;
      }
      const uint32_t prevState = st.state;
      const uint64_t stuckMs = now - ms->joiningSinceMs;
      nw_wifi_disconnect();
      sheng_wifi_wake();
      IOSleep(250);
      for (unsigned w = 250u; w < 1500u; w += 50u) {
        nw_wifi_status_get(&st);
        if (st.state < NW_STA_AUTH) break;
        IOSleep(50);
      }
      lck_mtx_lock(gLock);
      gAutoJoinInFlight = false;
      gAutoJoinSlotPlus1 = 0u;
      lck_mtx_unlock(gLock);
      ms->joiningSinceMs = 0ULL;
      ++ms->staleClearCount;
      log(6, "wifi-net: cleared stale joining state %u -> %u after %llu ms (#%u)",
          prevState, st.state, static_cast<unsigned long long>(stuckMs), ms->staleClearCount);
      if (st.state >= NW_STA_AUTH) {
        memset(&ms->io, 0, sizeof(ms->io));
        continue;
      }
    } else {
      ms->joiningSinceMs = 0ULL;
    }

    // Wait briefly if a fast failover scan is still on the air (typically <500ms).
    if (__atomic_load_n(&gScanning, __ATOMIC_ACQUIRE) && lostMs != 0ULL && now < lostMs + 3000ULL) {
      memset(&ms->io, 0, sizeof(ms->io));
      continue;
    }

    // Brief cooldown after an involuntary link drop before re-attempting.
    const uint64_t cooldownMs = (ms->io.count > 1u) ? 1500ULL : 3000ULL;
    if (lostMs != 0ULL && now < lostMs + cooldownMs) {
      memset(&ms->io, 0, sizeof(ms->io));
      continue;
    }

    // Look for any saved profile in the current non-stale BSS cache:
    // prefer freshly heard APs (age_ms <= 10000ms) in MRU order, then older non-stale entries.
    uint32_t bestFreshIdx = kMaxWifiProfiles;
    uint32_t bestAnyIdx = kMaxWifiProfiles;
    bool anyAltVisible = false;
    const int bssCount = nw_wifi_bss_count();
    for (uint32_t i = 0; i < ms->io.count; ++i) {
      const WifiPersistRecord &e = ms->io.entries[i];
      uint32_t minAge = 0xffffffffu;
      nw_bss_info b{};
      for (int k = 0; k < bssCount; ++k) {
        if (!nw_wifi_bss_get(k, &b) && !sheng_wifi_held_stale(b.age_ms) &&
            b.ssid_len == e.ssid_len && !memcmp(b.ssid, e.ssid, e.ssid_len)) {
          if (b.age_ms < minAge) minAge = b.age_ms;
        }
      }
      if (minAge != 0xffffffffu) {
        if (lastLostIdxPlus1 == 0u || i + 1u != lastLostIdxPlus1) anyAltVisible = true;
        if (now >= retryAfter[i]) {
          if (bestAnyIdx == kMaxWifiProfiles) bestAnyIdx = i;
          if (minAge <= 10000u && bestFreshIdx == kMaxWifiProfiles) bestFreshIdx = i;
        }
      }
    }

    // If no alternate saved AP is visible at all after 6s since link loss, allow retrying the dropped AP early.
    uint32_t bestIdx = (bestFreshIdx < ms->io.count) ? bestFreshIdx : bestAnyIdx;
    if (bestIdx == kMaxWifiProfiles && !anyAltVisible && lastLostIdxPlus1 >= 1u &&
        lastLostIdxPlus1 <= ms->io.count && lostMs != 0ULL && now >= lostMs + 6000ULL) {
      const uint32_t li = lastLostIdxPlus1 - 1u;
      const WifiPersistRecord &e = ms->io.entries[li];
      nw_bss_info b{};
      for (int k = 0; k < bssCount; ++k) {
        if (!nw_wifi_bss_get(k, &b) && !sheng_wifi_held_stale(b.age_ms) &&
            b.ssid_len == e.ssid_len && !memcmp(b.ssid, e.ssid, e.ssid_len)) {
          bestIdx = li;
          break;
        }
      }
    }

    if (bestIdx < ms->io.count) {
      const WifiPersistRecord &e = ms->io.entries[bestIdx];
      lck_mtx_lock(gLock);
      gLinkSuppressed = false;
      gKeyed = e.keyed != 0;
      gAuthUpper = e.auth_upper;
      gAutoJoinInFlight = true;
      gAutoJoinSlotPlus1 = bestIdx + 1u;
      gAssocResult = kAssocPending;
      lck_mtx_unlock(gLock);
      ++gPersistAttempts;
      const int r = nw_wifi_connect(e.ssid, e.ssid_len, nullptr,
                                    e.keyed ? e.key : nullptr,
                                    e.keyed ? e.key_len : 0u);
      if (r == 0) {
        sheng_wifi_wake();
      } else {
        lck_mtx_lock(gLock);
        gAutoJoinInFlight = false;
        gAutoJoinSlotPlus1 = 0u;
        lck_mtx_unlock(gLock);
      }
      lck_mtx_lock(gLock);
      if (bestIdx < ms->saved.count) {
        const uint32_t cf = ++ms->consecFails[bestIdx];
        const uint64_t bo = (cf <= 1u) ? 3000ULL : (cf <= 3u ? 8000ULL : (cf <= 6u ? 20000ULL : 60000ULL));
        ms->retryAfterMs[bestIdx] = now + bo;
      }
      lck_mtx_unlock(gLock);
      log(6, "wifi-net: persist auto-join #%u slot=%u/%u (ssid_len=%u keyed=%u auth=0x%x rc=%d)",
          gPersistAttempts, bestIdx + 1u, ms->io.count, e.ssid_len, e.keyed, e.auth_upper, r);
    } else if (now >= nextScanMs && !__atomic_load_n(&gScanning, __ATOMIC_ACQUIRE)) {
      static const uint32_t kCommonFreqs[] = {
        2412u, 2437u, 2462u, 5180u, 5200u, 5220u, 5240u, 5745u, 5765u, 5785u, 5805u, 5825u
      };
      uint32_t savedFreqs[kMaxWifiProfiles];
      uint32_t nSaved = 0;
      for (uint32_t i = 0; i < ms->io.count; ++i) {
        const uint32_t f = ms->io.entries[i].freq_mhz;
        if (f < 2400u || f > 7125u) continue;
        bool dup = false;
        for (uint32_t j = 0; j < nSaved; ++j) if (savedFreqs[j] == f) { dup = true; break; }
        if (!dup) savedFreqs[nSaved++] = f;
      }
      int sr;
      const unsigned phase = scanSeq % 4u;
      if (phase == 0u && nSaved > 0u) {
        sr = nw_wifi_scan_frequencies(nullptr, 0, savedFreqs, nSaved);
      } else if (phase == 3u) {
        const WifiPersistRecord &t = ms->io.entries[(scanSeq / 4u) % ms->io.count];
        sr = nw_wifi_scan_frequencies(t.ssid, t.ssid_len, kCommonFreqs, sizeof(kCommonFreqs) / sizeof(kCommonFreqs[0]));
      } else {
        sr = nw_wifi_scan_frequencies(nullptr, 0, kCommonFreqs, sizeof(kCommonFreqs) / sizeof(kCommonFreqs[0]));
      }
      ++scanSeq;
      if (sr == 0) sheng_wifi_wake();
      nextScanMs = now + 6000ULL;
      if (scanSeq <= 8) {
        log(6, "wifi-net: persist scan #%u (phase=%u saved_freqs=%u profiles=%u, held=%d) -> %d",
            scanSeq, phase, nSaved, ms->io.count, bssCount, sr);
      }
    }
    memset(&ms->io, 0, sizeof(ms->io));
  }
}

}  // namespace

extern "C" int peridot_wifi_scan_now(void) {
  int rc = nw_wifi_scan(nullptr, 0);
  sheng_wifi_wake();
  log(6, "wifi-net: serial scan requested rc=%d bss=%d", rc, nw_wifi_bss_count());
  return rc;
}

extern "C" int peridot_wifi_join_ssid(const char *ssid, const char *pass) {
  if (!ssid || !ssid[0]) return -1;
  const size_t sl = strnlen(ssid, 32);
  const size_t pl = (pass && pass[0]) ? strnlen(pass, 64) : 0u;
  const bool hasKey = (pl > 0u);
  int cnt = nw_wifi_bss_count();
  bool found = false;
  uint32_t freq = 0;
  int32_t rssi = 0;
  nw_bss_info b{};
  for (int i = 0; i < cnt; ++i) {
    if (!nw_wifi_bss_get(i, &b) && b.ssid_len == sl && !memcmp(b.ssid, ssid, sl)) {
      found = true;
      freq = b.freq_mhz;
      rssi = b.signal_dbm;
      break;
    }
  }
  gPower = true;
  gUserJoin = true;
  gLinkSuppressed = false;
  gAutoJoined = false;
  gAutoJoinInFlight = false;
  gUserExplicitLeave = false;
  gUserDisabledRadio = false;
  gAssocResult = kAssocPending;
  gKeyed = hasKey;
  gAuthUpper = 0;
  if (gLock) {
    WifiPersistRecord rec{};
    rec.magic = kWifiPersistMagic;
    rec.version = kWifiPersistVer;
    rec.ssid_len = static_cast<uint8_t>(sl);
    rec.key_len = static_cast<uint8_t>(hasKey ? pl : 0u);
    rec.keyed = hasKey ? 1u : 0u;
    rec.auth_upper = gAuthUpper;
    memcpy(rec.ssid, ssid, sl);
    if (hasKey) memcpy(rec.key, pass, pl);
    rec.checksum = wifi_persist_checksum(rec);
    lck_mtx_lock(gLock);
    gPendingCred = rec;
    gPendingCredValid = true;
    lck_mtx_unlock(gLock);
    memset(&rec, 0, sizeof rec);
  }
  __atomic_store_n(&gJoinPending, true, __ATOMIC_RELEASE);
  int r = nw_wifi_connect(reinterpret_cast<const uint8_t *>(ssid), sl, nullptr,
                          hasKey ? pass : nullptr, hasKey ? pl : 0u);
  if (!r) {
    sheng_wifi_wake();
  } else {
    gAssocResult = kAssocFailed;
    __atomic_store_n(&gJoinPending, false, __ATOMIC_RELEASE);
    if (gLock) { lck_mtx_lock(gLock); gPendingCredValid = false; lck_mtx_unlock(gLock); }
  }
  log(6, "wifi-net: serial join ssid='%s' sl=%zu pl=%zu bss=%d found=%d freq=%u rssi=%d rc=%d",
      ssid, sl, pl, cnt, found ? 1 : 0, freq, rssi, r);
  return r;
}

extern "C" void peridot_wifi_stat_line(char *buf, size_t cap) {
  if (!buf || cap == 0) return;
  nw_wifi_status st{};
  nw_wifi_status_get(&st);
  char ssid[33] = {};
  size_t sl = st.ssid_len < 32 ? st.ssid_len : 32;
  if (sl > 0) memcpy(ssid, st.ssid, sl);
  ssid[sl] = '\0';
  char link[48] = {};
  nw_wifi_link_state(link, static_cast<int>(sizeof(link)));
  snprintf(buf, cap,
           "pwr=%u st=%d assoc=%d key=%u bss=%d freq=%u rssi=%d ssid=%s link=[%s]",
           gPower ? 1u : 0u, static_cast<int>(st.state), gAssocResult,
           gKeyed ? 1u : 0u, nw_wifi_bss_count(), st.freq_mhz,
           static_cast<int>(st.signal_dbm), ssid[0] ? ssid : "-", link);
}

extern "C" void peridot_wifi_persist_stats(uint32_t out[8], char *ssidBuf, uint32_t ssidCap) {
  if (out) {
    out[0] = gPersistEnabled ? 1u : 0u;
    WifiPersistMultiState *ms = gMultiPersist;
    out[1] = ms ? ms->saved.count : (gCachedCredValid ? 1u : 0u);
    out[2] = gAutoJoined ? 1u : 0u;
    out[3] = gPersistSaves;
    out[4] = gPersistAttempts;
    out[5] = gPersistOk;
    out[6] = gPersistIgnDisassoc;
    out[7] = gPersistLastRc;
  }
  if (ssidBuf && ssidCap > 0) {
    ssidBuf[0] = 0;
    if (gLock && gCachedCredValid) {
      lck_mtx_lock(gLock);
      if (gCachedCredValid && gCachedCred.ssid_len > 0) {
        uint32_t n = gCachedCred.ssid_len;
        if (n >= ssidCap) n = ssidCap - 1u;
        for (uint32_t i = 0; i < n; ++i) {
          uint8_t c = gCachedCred.ssid[i];
          ssidBuf[i] = (c >= 0x20 && c < 0x7f) ? static_cast<char>(c) : '?';
        }
        ssidBuf[n] = 0;
      }
      lck_mtx_unlock(gLock);
    }
  }
}

// Rows for the board log (none before the network side started): what the receive path handed to the stack, the sizes of its
// batches and, with log-wifi=1, where its time on the WiFi thread went and in which order TCP segments arrived (note_order).
extern "C" unsigned sheng_wifi_rx_rows(char rows[][120], unsigned max) {
  unsigned n = 0;
  if (!gGrp) return 0;
  if (n < max) snprintf(rows[n++], 120, "frames %u refused %u/%d nobuf %u batches %u refills %u retries %u chained %u tx-refused %u", gRxFrames, gRxErrors,
                        gRxLastError, gRxNoBuffer, gRxBatches, gRxBulkAllocations, gRxAllocRetries, gRxChains, gTxRefused);
  if (n < max) snprintf(rows[n++], 120, "batch 1:%u 2:%u 4:%u 8:%u 16:%u 32:%u 64:%u", gRxBatchSizes[0], gRxBatchSizes[1], gRxBatchSizes[2],
                        gRxBatchSizes[3], gRxBatchSizes[4], gRxBatchSizes[5], gRxBatchSizes[6]);
  if (!gRxProfile) return n;
  uint64_t alloc = 0, copy = 0, input = 0;
  absolutetime_to_nanoseconds(gRxTime.alloc, &alloc); absolutetime_to_nanoseconds(gRxTime.copy, &copy); absolutetime_to_nanoseconds(gRxTime.input, &input);
  if (n < max) snprintf(rows[n++], 120, "time ms buffers %llu copy %llu input %llu | tcp in-order %u ahead %u late %u", static_cast<unsigned long long>(alloc / 1000000),
                        static_cast<unsigned long long>(copy / 1000000), static_cast<unsigned long long>(input / 1000000), gTcp.inOrder, gTcp.ahead, gTcp.late);
  if (n < max) snprintf(rows[n++], 120, "tcp gaps closed after <2ms %u <10ms %u <50ms %u <150ms %u more %u", gTcp.closed[0], gTcp.closed[1], gTcp.closed[2],
                        gTcp.closed[3], gTcp.closed[4]);
  return n;
}

// Called once the module has a station interface and a hardware address.
extern "C" void sheng_wifi_net_start(const uint8_t mac[6]) {
  if (gIf) return;
#if SHENG_WIFI_ETHERNET
  if (gGrp) return;   // the ifnet comes later there
#endif
  memcpy(gMac, mac, 6);
  gGrp = lck_grp_alloc_init("wifi-net", LCK_GRP_ATTR_NULL); gLock = lck_mtx_alloc_init(gGrp, LCK_ATTR_NULL);
  { uint32_t diagnostics = 0; PE_parse_boot_argn("log-wifi", &diagnostics, sizeof diagnostics); gRxProfile = diagnostics != 0; }
#if SHENG_WIFI_ETHERNET
  (void)if_event_stub;
  // ShengEthernet starts with the late probes, long before the module's firmware is up; it is waited for a little all the same.
  // Its interface hands the wireless framework's Apple80211 requests to the same handler as the module's own interface elsewhere.
  int (*const request)(unsigned long, void *) = [](unsigned long cmd, void *data) -> int { return if_ioctl(nullptr, cmd, data); };
  // The same request from the interface's user client: the 40-byte request and its data in a kernel buffer of `capacity` bytes.
  int (*const kernelRequest)(unsigned long, void *, void *, uint32_t) = [](unsigned long cmd, void *req, void *buffer, uint32_t capacity) -> int {
    if (cmd != SIOCGA80211 && cmd != SIOCSA80211) return EOPNOTSUPP;
    apple80211req rq; memcpy(&rq, req, sizeof rq);
    rq.req_kernel = 1; rq.req_data = reinterpret_cast<user_addr_t>(buffer);
    if (rq.req_len > capacity) rq.req_len = capacity;
    if (!rq.req_len) rq.req_data = 0;
    const int e = if_ioctl(kKernelRequest, cmd, &rq);
    static_cast<apple80211req *>(req)->req_val = rq.req_val; static_cast<apple80211req *>(req)->req_len = rq.req_len;
    return e;
  };
  bool attached = false;
  for (unsigned waited = 0; !(attached = sheng_ethernet_wifi_attach(ethernet_output, request, kernelRequest)) && waited < 30000; waited += 100) IOSleep(100);
  if (!attached) { log(3, "wifi-net: no Ethernet controller (ethernet=1) to carry the module's frames"); return; }
  gIf = sheng_ethernet_ifnet();
  nw_wifi_set_events(&gEvents);
  { uint32_t aj = 0; PE_parse_boot_argn("wifi-aj", &aj, sizeof aj);
    thread_t t = nullptr; if (aj && kernel_thread_start(autoJoin, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
    t = nullptr; if (kernel_thread_start(trafficLog, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t); }
  log(6, "wifi-net: carried by en0 (ShengEthernet), hardware address %02x:%02x:%02x:%02x:%02x:%02x, ifnet %s", mac[0], mac[1], mac[2], mac[3],
      mac[4], mac[5], gIf ? "attached" : "not yet named");
#else
  struct ifnet_init_eparams p; memset(&p, 0, sizeof p);
  p.ver = IFNET_INIT_CURRENT_VERSION; p.len = sizeof p; p.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO; p.name = "en"; p.unit = 0; p.family = IFNET_FAMILY_ETHERNET; p.subfamily = IFNET_SUBFAMILY_WIFI; p.type = IFT_ETHER;
  p.output = if_output; p.demux = ether_demux; p.add_proto = ether_add_proto; p.del_proto = ether_del_proto; p.check_multi = ether_check_multi; p.framer = ether_frameout;
  p.ioctl = if_ioctl; p.event = if_event_stub; static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }; p.broadcast_addr = bcast; p.broadcast_len = 6;
  // Without NX_NOAUTO the stack puts a compatibility nexus in front of a Wi-Fi "en" interface, and its input no longer goes through the
  // interface's own input thread.
  ifnet_t ifp = nullptr; errno_t e = ifnet_allocate_extended(&p, &ifp);
  if (e || !ifp) { log(3, "wifi-net: ifnet allocation failed: %d", e); return; }
  ifnet_set_mtu(ifp, 1500); ifnet_set_flags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff); ifnet_set_baudrate(ifp, 54000000ULL);
  ifnet_set_hdrlen(ifp, 14); ifnet_set_addrlen(ifp, 6); ifnet_set_eflags(ifp, IFEF_ENQUEUE_MULTI, IFEF_ENQUEUE_MULTI);
  e = ifnet_attach(ifp, nullptr);
  if (e) { log(3, "wifi-net: ifnet attach failed: %d", e); ifnet_release(ifp); return; }
  ifnet_set_lladdr(ifp, mac, 6);
  // A driver of its own interface attaches the packet filter itself: the DHCP client sends through it while the interface has no address.
  e = bpf_attach(ifp, DLT_EN10MB, 14, nullptr, nullptr); if (e) log(3, "wifi-net: packet filter attach failed: %d", e);
  gIf = ifp; ifnet_set_flags(ifp, IFF_UP, IFF_UP);
  nw_wifi_set_events(&gEvents);
  publish_registry("en0");
  // Unattended test credentials are used only with an explicit opt-in; persisted auto-reconnect is enabled by default (wifi-persist=0 to disable).
  { uint32_t aj = 0; PE_parse_boot_argn("wifi-aj", &aj, sizeof aj);
    uint32_t wp = 1; PE_parse_boot_argn("wifi-persist", &wp, sizeof wp);
    gPersistEnabled = (wp != 0);
    thread_t t = nullptr; if (aj && kernel_thread_start(autoJoin, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
    t = nullptr; if (kernel_thread_start(trafficLog, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
    t = nullptr; if (gPersistEnabled && kernel_thread_start(persistWifiThread, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t); }
  log(6, "wifi-net: en0 is up, hardware address %02x:%02x:%02x:%02x:%02x:%02x, capabilities 0x%x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
      ifnet_capabilities_enabled(ifp));
#endif
}
