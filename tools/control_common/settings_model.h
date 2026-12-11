// Virgil Control (all platforms): the settings dialog's fields, read from and
// written back to virgil.conf text (comments and layout are kept).
#pragma once

#include <string>
#include <vector>

#include "api.h"
#include "diagnostics_model.h"

namespace vc {

struct SettingsForm {
  std::string name = "Virgil";
  // Network interface: 0 = automatic, otherwise index + 1 into `ifaces`
  // (loopback interfaces are left out of the list).
  std::vector<Interface> ifaces;
  int iface_index = 0;
  int rate_index = 1;  // into kRates
  unsigned tx_channels = 8, rx_channels = 8;
  std::string rx_latency_ms = "4", tx_latency_ms = "4";
  // Mixing tick ([device] tick_us): the menu offers kTicks; another value
  // from a hand-edited file is kept (and listed) until changed.
  unsigned tick_us = 1000;
  // Low-latency transmit ([device] tx_packet_frames / tx_wake_margin_us),
  // file-only settings: they change the smallest transmit latency.
  unsigned tx_packet_frames = 0, tx_wake_margin_us = 0;  // 0 = automatic
  // macOS: smallest output safety offset ([device] output_margin_us).
  unsigned output_margin_us = 10000;
  bool local_clock = false;  // clock = free
  bool master_capable = false;
  bool wifi = false;  // [ptp] wifi: the clock filter for Wi-Fi networks
  // macOS: awdl0 (AirDrop, Sidecar...) kept off while Virgil runs ([device] pause_awdl).
  bool pause_awdl = false;
  // macOS event mode ([event]): items applied while the engine runs.
  bool event_mode = false;
  bool event_pause_awdl = false;
  bool event_no_default_route = false;
  bool event_wifi_off = false;
  // macOS: real-time threads in their own Audio Workgroup ([device] audio_workgroup).
  bool audio_workgroup = false;
  // Web panel from other computers ([device] remote_access / remote_password).
  // Only this computer may change these (the daemon refuses remote clients).
  bool remote_access = false;
  std::string remote_password;

  // Labels for the interface menu, matching `iface_index`.
  std::vector<std::string> iface_labels() const;
};

extern const char* const kRates[4];
extern const char* const kRateLabels[4];
extern const char* const kRxLatencies[9];
extern const char* const kTxLatencies[7];  // at the 1 ms tick (tx_latency_presets(1000))

// Mixing tick choices: 1 ms (default), 0.5 ms, and for low transmit latency
// 0.25 and 0.125 ms (more CPU).
constexpr int kTickCount = 4;
extern const unsigned kTicks[kTickCount];
extern const char* const kTickLabels[kTickCount];
// Network packet size ([device] tx_packet_frames): standard (up to 32
// frames, 0), short (16) and very short (8) for low transmit latency.
constexpr int kPacketCount = 3;
extern const unsigned kPackets[kPacketCount];
extern const char* const kPacketLabels[kPacketCount];
std::vector<std::string> packet_labels(const SettingsForm& f);
int packet_index(const SettingsForm& f);
unsigned packet_of_index(const SettingsForm& f, int index);
// macOS output margin ([device] output_margin_us) choices, in us.
constexpr int kOutMarginCount = 5;
extern const unsigned kOutMargins[kOutMarginCount];
extern const char* const kOutMarginLabels[kOutMarginCount];
std::vector<std::string> out_margin_labels(const SettingsForm& f);
int out_margin_index(const SettingsForm& f);
unsigned out_margin_of_index(const SettingsForm& f, int index);
// Menu entries for `f.tick_us`: kTickLabels, plus "0.25 ms (from the
// configuration file)" when the file has another value.
std::vector<std::string> tick_labels(const SettingsForm& f);
// Index of f.tick_us in tick_labels(f), and the tick of an index.
int tick_index(const SettingsForm& f);
unsigned tick_of_index(const SettingsForm& f, int index);
// The smallest transmit latency the daemon accepts at a tick, in ms: two
// ticks + 1.5 ms (3.5 ms at 1 ms, 2.5 ms at 0.5 ms; virgil::Config::
// min_tx_latency_us).
double min_tx_latency_ms(unsigned tick_us);
// Transmit latency menu entries for a tick, from its minimum up to 40 ms.
std::vector<std::string> tx_latency_presets(unsigned tick_us);
// "(3.5 ms minimum)".
std::string tx_latency_min_text(unsigned tick_us);
// The same for the form's file settings (sample rate, tx_packet_frames,
// tx_wake_margin_us) at a tick; equals the forms above without them.
double min_tx_latency_ms(const SettingsForm& f, unsigned tick_us);
std::vector<std::string> tx_latency_presets(const SettingsForm& f, unsigned tick_us);
std::string tx_latency_min_text(const SettingsForm& f, unsigned tick_us);
// One-click presets in Settings. They only fill the form (Apply saves it):
//  SuperLowLatency: 0.125 ms tick, 8-frame packets, 1 ms transmit / 0.5 ms
//    receive latency, 1 ms output margin (the README's fastest measured
//    setting; a quiet, fast Mac on a wired network, more CPU).
//  LowLatency: 0.25 ms tick, 16-frame packets, 1.25 ms transmit / 1 ms
//    receive latency, 2 ms output margin (wired network, pro audio apps).
//  Balanced: 0.5 ms tick, 16-frame packets, 2.5 ms transmit / 2 ms receive
//    latency, 3 ms output margin: about 1.4 ms of room for the sending
//    thread to be held, between LowLatency (0.4 ms) and Standard (1.5 ms).
//  WiFi: the README's Wi-Fi settings: 1 ms tick, standard packets, 20 ms
//    both ways, the Wi-Fi clock filter, not clock leader, 10 ms margin.
//  Standard: the defaults (4 ms both ways, as Dante Virtual Soundcard).
enum class Preset { SuperLowLatency, LowLatency, Balanced, WiFi, Standard };
void apply_preset(SettingsForm& f, Preset p);
// Why f.tx_latency_ms cannot be saved at f.tick_us, or "".
std::string tx_latency_problem(const SettingsForm& f);
// The note for a transmit latency above 40 ms (allowed, up to 200 ms, but
// not every receiver buffers that much), or "".
std::string tx_latency_warning(const SettingsForm& f);

// The line under the transmit latency field: the daemon's suggestion (or
// its progress), "" without one. `form_tick_us` is the tick chosen in the
// dialog: a suggestion measured at another tick says so.
std::string tx_suggestion_note(const TxSuggestion& s, unsigned form_tick_us);
// Whether "Apply suggestion" should be offered (ready, different from the
// current setting, measured at the tick chosen in the dialog).
bool tx_suggestion_applicable(const TxSuggestion& s, unsigned form_tick_us);

// Fill the form from the daemon's /api/config text and /api/interfaces list.
SettingsForm load_settings(const std::string& conf, const std::vector<Interface>& all_ifaces);
// Why the remote access fields cannot be saved, or "" (the daemon's rules:
// with remote access on, a password of at least 8 characters, no quotes or
// control characters).
std::string remote_access_problem(const SettingsForm& f);
// Write the form back into the configuration text.
std::string apply_settings(const std::string& conf, const SettingsForm& f);

// POSTs the configuration; on failure `error` holds a message for the user.
// Applies the form to the configuration as it is now (fetched again, so
// changes made elsewhere while the dialog was open, such as Stop or a channel
// renamed in Dante Controller, are kept) and saves it; retries when it
// changes in between.
bool save_settings(unsigned port, const SettingsForm& f, std::string* error);

}  // namespace vc
