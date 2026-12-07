use std::net::{IpAddr, Ipv4Addr, UdpSocket};
use std::num::Wrapping;
use std::sync::atomic::{AtomicBool, AtomicUsize};
use std::sync::{Arc, RwLock};
use std::thread::JoinHandle;
use std::{collections::BTreeMap, net::SocketAddr, sync::atomic::AtomicU32, time::Duration};

use atomic::Ordering;
use futures::FutureExt;
use itertools::Itertools;
use rand::rngs::SmallRng;
use rand::{thread_rng, Rng, SeedableRng};
use tokio::sync::watch;
use tokio::{select, sync::mpsc};

use super::samples_utils::*;
use super::tx_multicasts::MEDIA_PORT;
use crate::device_server::TransferNotifier;
use crate::media_clock::async_clock_receiver_to_realtime;
use crate::ring_buffer::{ProxyToSamplesBuffer, RBOutput};
use crate::util::os::set_current_thread_realtime_period;
use crate::util::real_time_box_channel::RealTimeBoxReceiver;
use crate::util::thread::run_future_in_new_thread;
use crate::{
  common::Sample,
  media_clock::{ClockOverlay, MediaClock},
  net_utils::MTU,
  protocol::flows_control::FlowHandle,
};
use crate::{common::*, device_info::DeviceInfo};

pub const FPP_MIN: u16 = 2;
pub const FPP_MAX: u16 = 256;
pub const FPP_MAX_ADVERTISED: u16 = 32;

// Virgil patch: largest packet (frames) this device sends, FPP_MAX_ADVERTISED
// unless the host asks for shorter packets (lower transmit latency: a packet
// can only go out once its last frame is mixed). Advertised to receivers,
// used for multicast flows, and unicast requests for longer packets are
// refused.
static TX_MAX_FPP: std::sync::atomic::AtomicU16 = std::sync::atomic::AtomicU16::new(FPP_MAX_ADVERTISED);

// Virgil patch: how late a packet longer than tx_max_fpp may arrive.
// A request above FPP_MAX_ADVERTISED cannot come from a receiver that follows
// what we advertise: Dante Virtual Soundcard asks for 60 frames whatever we
// offer, and buffers at least 4 ms. Refusing it left the subscription red
// for as long as Virgil's own receive latency was low.
fn long_packet_budget_ns(fpp: usize, rx_latency_ns: u64) -> u64 {
  if fpp > FPP_MAX_ADVERTISED as usize {
    2_000_000
  } else {
    rx_latency_ns.min(4_000_000) / 2
  }
}

/// Set the largest packet the device sends (clamped to FPP_MIN..=FPP_MAX_ADVERTISED; 0 = default).
pub fn set_tx_max_fpp(frames: u16) {
  let v = if frames == 0 { FPP_MAX_ADVERTISED } else { frames.clamp(FPP_MIN, FPP_MAX_ADVERTISED) };
  TX_MAX_FPP.store(v, Ordering::Relaxed);
}

pub fn tx_max_fpp() -> u16 {
  TX_MAX_FPP.load(Ordering::Relaxed)
}
// Virgil patch: 64 (was 32), for 128 transmit channels to receivers that ask
// for few channels per flow, with room for flows being re-requested.
pub const MAX_FLOWS: u32 = 64;
pub const MAX_CHANNELS_IN_FLOW: u16 = 8;
pub const KEEPALIVE_TIMEOUT_SECONDS: Clock = 4;
pub const DISCONTINUITY_THRESHOLD_SAMPLES: usize = 192000;
const BUFFERED_SAMPLES_PER_CHANNEL: usize = 65536;
pub const SELECT_THRESHOLD: Duration = Duration::from_millis(100);
pub const PROCESS_EVENTS_INTERVAL: Duration = Duration::from_millis(33);
pub const MIN_SLEEP: Duration = Duration::from_millis(0); // to save CPU cycles, TODO: make it configurable via some "eco mode" flag
/// Virgil patch: the longest the thread sleeps before looking at the clock
/// again. When the media clock steps backwards (an engine restart, before
/// PTP locks to the Dante leader and steps the clock by decades), a flow's
/// next packet time lies far in the future: the thread slept until then,
/// only woken by commands that do not transmit, so the flow never sent
/// again and receivers re-requested it forever (patch had to be redone by
/// hand). Waking at least this often lets transmit() see the discontinuity
/// and realign the flow.
pub const MAX_IDLE_SLEEP: Duration = Duration::from_millis(500);

// it's better to have the clock in the past than in the future - otherwise Dante devices receiving from us go mad and fart
pub const CLOCK_OFFSET_NS: ClockDiff = -500_000;

pub type SamplesRequestCallback = Box<dyn FnMut(Clock, usize, &mut [Sample]) + Send + 'static>;

struct Flow {
  socket: UdpSocket,
  channel_indices: Vec<Option<usize>>,
  next_ts: LongClock,
  fpp: usize,
  bytes_per_sample: usize,
  expires: Option<Clock>,
  expired: Arc<AtomicBool>,
  // Virgil patch: a packet was sent since the last (re)bootstrap. Until then
  // a big lag or clock jump is the flow starting, not a dropout.
  running: bool,
  // Virgil patch: frames by which this flow's packets go out later than the
  // send delay (computed for tx_max_fpp-frame packets) covers: a packet of
  // fpp > tx_max_fpp frames can only go once its last frame is mixed.
  // next_ts stays the send time; the frames sent (and their timestamp) are
  // this much earlier.
  extra_delay: usize,
}

/// Virgil patch: how much later than the send delay a packet of `fpp`
/// frames has to go out.
fn extra_delay_frames(fpp: usize) -> usize {
  fpp.saturating_sub(tx_max_fpp() as usize)
}

/// Virgil patch: the first send time after `now` of a flow whose packets
/// carry frames starting on `fpp` boundaries, sent `delay` frames after them.
fn first_send_ts(now: LongClock, fpp: usize, delay: usize) -> LongClock {
  let base = now.wrapping_sub(delay as LongClock);
  let remainder = base % (fpp as LongClock);
  base.wrapping_add(fpp as LongClock - remainder).wrapping_add(delay as LongClock)
}

impl Flow {
  fn bootstrap_next_ts(&mut self, now: LongClock) {
    self.next_ts = first_send_ts(now, self.fpp, self.extra_delay);
    self.running = false;
  }
  fn keep_alive(&mut self, now: Clock, sample_rate: u32) {
    self.expires.as_mut().map(|expires| {
      *expires = now.wrapping_add(KEEPALIVE_TIMEOUT_SECONDS * sample_rate as Clock);
    });
  }
}

#[derive(Debug)]
enum Command {
  NoOp,
  Shutdown,
  AddFlow {
    index: usize,
    socket: UdpSocket,
    channel_indices: Vec<Option<usize>>,
    fpp: usize,
    bytes_per_sample: usize,
    needs_keepalives: bool,
    expired: Arc<AtomicBool>,
  },
  RemoveFlow {
    index: usize,
  },
  SetChannels {
    index: usize,
    channel_indices: Vec<Option<usize>>,
  },
}

struct FlowsTransmitterInternal<P: ProxyToSamplesBuffer> {
  commands_receiver: mpsc::Receiver<Command>,
  clock_recv: RealTimeBoxReceiver<Option<ClockOverlay>>,
  sample_rate: u32,
  flows: Vec<Option<Flow>>,
  clock: MediaClock,
  channels_sources: Vec<RBOutput<Sample, P>>,
  send_latency_samples: usize,
  clock_offset_samples: LongClockDiff,
  max_lag_samples: usize,
  timestamp_shift: ClockDiff,
  tx_source_bit_depth: u8,
  current_timestamp: Arc<AtomicUsize>,
  on_transfer: Option<TransferNotifier>,
  // Virgil patch: late-wakeup log lines are rate-limited (they are counted
  // in tx_stats): media time before which further ones are only counted.
  lag_log_quiet_until: Option<Clock>,
  lag_logs_suppressed: u64,
  // Virgil patch: the same for packets that could not be sent.
  send_log_quiet_until: Option<Clock>,
  send_logs_suppressed: u64,
  // Virgil patch: slowest send() of the previous transmit() round and the
  // overshoot of the last sleep, in ns (to explain a late wakeup).
  prev_round_max_send_ns: u64,
  last_oversleep_ns: u64,
  //callback: SamplesRequestCallback,
}

enum SendFailure {
  Short(usize),
  Error(std::io::ErrorKind),
}

/// Virgil patch: samples a running flow that woke `lag` samples late (lag >
/// `max_lag`) skips: whole packets, just enough that what is left of the
/// backlog is at most `max_lag` old. The flow keeps its packet phase.
fn late_skip_samples(lag: ClockDiff, max_lag: usize, fpp: usize) -> usize {
  let excess = (lag.max(0) as usize).saturating_sub(max_lag);
  excess.div_ceil(fpp) * fpp
}

/// Virgil patch: the cause of a late wakeup for the dropout log line, from
/// the slowest send() of the round before and the overshoot of the sleep
/// before this round (both in ns).
fn late_cause(prev_send_ns: u64, oversleep_ns: u64) -> String {
  let ms = |ns: u64| ns as f64 / 1e6;
  let slow = super::tx_stats::SLOW_CALL_NS;
  if prev_send_ns > slow && prev_send_ns >= oversleep_ns {
    format!(
      "(cause: send() blocked {:.1} ms in the network stack; sleep overshoot {:.1} ms)",
      ms(prev_send_ns),
      ms(oversleep_ns)
    )
  } else if oversleep_ns > slow {
    format!(
      "(cause: the thread woke {:.1} ms late from sleep; slowest send() {:.1} ms)",
      ms(oversleep_ns),
      ms(prev_send_ns)
    )
  } else {
    format!(
      "(cause unclear: slowest send() {:.2} ms, sleep overshoot {:.2} ms; held between the calls)",
      ms(prev_send_ns),
      ms(oversleep_ns)
    )
  }
}

impl<P: ProxyToSamplesBuffer> FlowsTransmitterInternal<P> {
  // Virgil patch: a closed command channel (the transmitter is gone) ends
  // the thread instead of reading as "no command" forever.
  fn try_command(&mut self) -> Command {
    match self.commands_receiver.try_recv() {
      Ok(c) => c,
      Err(mpsc::error::TryRecvError::Empty) => Command::NoOp,
      Err(mpsc::error::TryRecvError::Disconnected) => Command::Shutdown,
    }
  }
  #[inline(always)]
  fn should_dither(&self, output_bit_depth: u8) -> bool {
    self.tx_source_bit_depth > output_bit_depth
  }

  fn now(&self) -> Option<LongClock> {
    self.clock.now_in_timebase(self.sample_rate as u64)
  }

  #[inline(always)]
  fn transmit(&mut self, dither_rng: &mut SmallRng, now: LongClock, process_events: bool) {
    let mut tmp_samples = [0 as Sample; FPP_MAX as usize];
    let mut pbuff = [0u8; MTU];
    let sample_rate = self.sample_rate;
    let max_awake_time_samples = (self.sample_rate / 200) as ClockDiff;
    let max_lag_samples = self.max_lag_samples;
    let mut iterations = 0;
    let mut max_missing_samples = 0;
    let dither_16 = self.should_dither(16);
    let dither_24 = self.should_dither(24);
    let mut late_counted = false;
    let mut wakeup_lag: ClockDiff = 0;
    let mut measured = false; // Virgil patch: a running flow's lag was seen
    // Virgil patch: why a wakeup was late: the slowest send() of the round
    // before and how late the sleep before this round ended.
    let prev_send_ns = std::mem::take(&mut self.prev_round_max_send_ns);
    let oversleep_ns = std::mem::take(&mut self.last_oversleep_ns);
    let mut round_max_send_ns: u64 = 0;
    for flow in &mut self.flows.iter_mut().filter_map(|opt| opt.as_mut()) {
      if flow.expired.load(Ordering::Relaxed) {
        continue;
      }
      let channels_in_flow = flow.channel_indices.len();
      let stride = channels_in_flow * flow.bytes_per_sample;
      let lag = wrapped_diff(now as Clock, flow.next_ts as Clock);
      // Virgil patch: only a flow that has been sending can drop out; right
      // after AddFlow / resuscitation / a clock start the "lag" is just the
      // distance to the first packet. Late wakeups are counted (tx_stats),
      // clock jumps are worded as such, start-ups are silent.
      let jump_ms = |lag: ClockDiff| lag as i64 * 1000 / sample_rate as i64;
      if flow.running && lag >= 0 && lag <= DISCONTINUITY_THRESHOLD_SAMPLES as ClockDiff {
        wakeup_lag = wakeup_lag.max(lag);
        measured = true;
      }
      if lag > max_lag_samples as ClockDiff {
        if !flow.running {
          // starting: nothing was dropped
          flow.bootstrap_next_ts(now);
        } else if lag > DISCONTINUITY_THRESHOLD_SAMPLES as ClockDiff {
          flow.bootstrap_next_ts(now);
          super::tx_stats::clock_jump();
          error!("media clock jumped by {} ms on a running flow", jump_ms(lag));
        } else {
          // Virgil patch: a late wakeup keeps the flow's phase and skips only
          // the packets that are older than max_lag_samples (receivers could
          // not play them anyway); the rest of the backlog is sent below.
          let dropped = late_skip_samples(lag, max_lag_samples, flow.fpp);
          flow.next_ts = flow.next_ts.wrapping_add(dropped as LongClock);
          super::tx_stats::late_wakeup(lag as u64, dropped as u64, !late_counted);
          if !late_counted {
            let quiet = self.lag_log_quiet_until.is_some_and(|t| wrapped_diff(now as Clock, t) < 0);
            if quiet {
              self.lag_logs_suppressed += 1;
            } else {
              let more = std::mem::take(&mut self.lag_logs_suppressed);
              let cause = late_cause(prev_send_ns, oversleep_ns);
              if more > 0 {
                error!("tx lag of {lag} samples detected, dropout occurs! {cause} ({more} more since the last such line)");
              } else {
                error!("tx lag of {lag} samples detected, dropout occurs! {cause}");
              }
              self.lag_log_quiet_until = Some((now as Clock).wrapping_add(sample_rate as Clock));
            }
          }
          late_counted = true;
        }
      }
      if lag < -(DISCONTINUITY_THRESHOLD_SAMPLES as ClockDiff) {
        if flow.running {
          super::tx_stats::clock_jump();
          error!("media clock jumped by {} ms on a running flow", jump_ms(lag));
        }
        flow.bootstrap_next_ts(now);
      }
      pbuff[9..9 + stride * flow.fpp].fill(0);
      while wrapped_diff(now as Clock, flow.next_ts as Clock) >= 0 {
        pbuff[0] = 2u8; // ???
        // Virgil patch: label packets with the media time of the samples they
        // carry, i.e. now minus the send delay.
        // Virgil patch: a long-packet flow sends extra_delay later; the frames
        // it carries are the same as without it.
        let frames_ts = flow.next_ts.wrapping_sub(flow.extra_delay as LongClock);
        let packet_ts = frames_ts
          .wrapping_sub(self.send_latency_samples as LongClock)
          .wrapping_add_signed(self.clock_offset_samples) /* .wrapping_sub(flow.fpp) */; // ???
        let seconds = packet_ts / (sample_rate as LongClock);
        let subsec_samples = packet_ts % (sample_rate as LongClock);
        pbuff[1..5].copy_from_slice(&(seconds as u32).to_be_bytes());
        pbuff[5..9].copy_from_slice(&(subsec_samples as u32).to_be_bytes());
        let start_ts = (frames_ts as Clock).wrapping_add_signed(self.timestamp_shift);
        for (index_in_flow, &ch_opt) in flow.channel_indices.iter().enumerate() {
          if let Some(ch_index) = ch_opt {
            //(self.callback)(flow.next_ts, ch_index, &mut tmp_samples[0..flow.fpp]);
            // TODO remove not really necessary copy to tmp_samples, write_*_samples could read directly from ring buffer
            let r =
              self.channels_sources[ch_index].read_at(start_ts as usize, &mut tmp_samples[0..flow.fpp]);
            if r.useful_start_index != 0 || r.useful_end_index != flow.fpp {
              /* error!(
                  "didn't have enough samples, transmitting silence. {} {}",
                  r.useful_start_index,
                  flow.fpp - r.useful_end_index
              ); */

              tmp_samples[0..r.useful_start_index].fill(0);
              tmp_samples[r.useful_end_index..].fill(0);

              let missing_samples = r.useful_start_index + flow.fpp - r.useful_end_index;
              max_missing_samples = max_missing_samples.max(missing_samples);
            }
            let start = 9 + index_in_flow * flow.bytes_per_sample;
            let samples = &tmp_samples[0..flow.fpp];
            match flow.bytes_per_sample {
              2 => write_s16_samples::<_, SmallRng>(
                samples,
                &mut pbuff,
                start,
                stride,
                if dither_16 { Some(dither_rng) } else { None },
              ),
              3 => write_s24_samples::<_, SmallRng>(
                samples,
                &mut pbuff,
                start,
                stride,
                if dither_24 { Some(dither_rng) } else { None },
              ),
              4 => write_s32_samples::<_, SmallRng>(samples, &mut pbuff, start, stride, None),
              other => {
                error!("BUG: unsupported bytes per sample {}", other);
              }
            }
          }
        }
        let to_send = 9 + stride * flow.fpp;
        // Virgil patch: a packet that cannot be sent is dropped (counted,
        // logged at most once a second), not retried: retrying in a tight
        // loop blocked the other flows and logged every attempt.
        // Virgil patch: time every send(); a slow one means the kernel's
        // network stack held the thread (told apart from a late wakeup in
        // the dropout log line and the diagnostics).
        let send_start = std::time::Instant::now();
        let first = flow.socket.send(&pbuff[0..to_send]);
        let send_ns = send_start.elapsed().as_nanos() as u64;
        super::tx_stats::send_duration(send_ns);
        round_max_send_ns = round_max_send_ns.max(send_ns);
        let mut sent = match first {
          Ok(written) if written == to_send => Ok(()),
          Ok(written) => Err(SendFailure::Short(written)),
          Err(e) => Err(SendFailure::Error(e.kind())),
        };
        // Virgil patch: macOS refused a single packet now and then with
        // HostUnreachable (once every 15-20 min on a running flow, likely
        // while it refreshed the receiver's ARP entry, max_age 20 min) while
        // the next ones went out: try such a packet once more right away.
        if let Err(SendFailure::Error(kind @ (std::io::ErrorKind::HostUnreachable | std::io::ErrorKind::NetworkUnreachable))) = sent {
          sent = match flow.socket.send(&pbuff[0..to_send]) {
            Ok(written) if written == to_send => {
              info!("tx packet sent on the second try after send error {kind:?}");
              Ok(())
            }
            Ok(written) => Err(SendFailure::Short(written)),
            Err(e) => Err(SendFailure::Error(e.kind())),
          };
        }
        flow.next_ts = flow.next_ts.wrapping_add(flow.fpp as LongClock);
        match sent {
          Ok(()) => flow.running = true,
          Err(failure) => {
            super::tx_stats::send_error();
            let quiet = self.send_log_quiet_until.is_some_and(|t| wrapped_diff(now as Clock, t) < 0);
            if quiet {
              self.send_logs_suppressed += 1;
            } else {
              let more = std::mem::take(&mut self.send_logs_suppressed);
              match (failure, more) {
                (SendFailure::Short(written), 0) => {
                  warn!("tx packet dropped: sent {written} of {to_send} bytes")
                }
                (SendFailure::Short(written), more) => warn!(
                  "tx packet dropped: sent {written} of {to_send} bytes ({more} more dropped since the last such line)"
                ),
                (SendFailure::Error(kind), 0) => warn!("tx packet dropped: send error {kind:?}"),
                (SendFailure::Error(kind), more) => {
                  warn!("tx packet dropped: send error {kind:?} ({more} more dropped since the last such line)")
                }
              }
              self.send_log_quiet_until = Some((now as Clock).wrapping_add(sample_rate as Clock));
            }
          }
        }
        iterations += 1;
        if (iterations % 16) == 0 {
          if let Some(real_now) = self.clock.wrapping_now_in_timebase(self.sample_rate as u64) {
            let diff = wrapped_diff(real_now.try_into().unwrap(), now as Clock);
            if diff > max_awake_time_samples {
              // Virgil patch: no sleep here (it delayed every flow by 2 ms
              // more); give up this round so the main loop can process
              // commands, and let other threads run.
              warn!("blocked for {diff} samples, yielding to avoid CPU lockup");
              super::tx_stats::wakeup_lag(wakeup_lag as u64, sample_rate);
              if measured {
                super::tx_stats::running_wakeup();
              }
              std::thread::yield_now();
              self.prev_round_max_send_ns = round_max_send_ns;
              return;
            }
          }
        }
      }
      if process_events && flow.expires.is_some() {
        if let Ok(_) = flow.socket.recv(&mut pbuff) {
          flow.keep_alive(now as Clock, sample_rate);
        } else if wrapped_diff(flow.expires.unwrap(), now as Clock) < 0 {
          flow.expired.store(true, Ordering::Release);
          info!("flow dst {:?} expired (no keepalives received)", flow.socket.peer_addr().ok());
        }
      }
    }
    super::tx_stats::wakeup_lag(wakeup_lag as u64, sample_rate);
    if measured {
      super::tx_stats::running_wakeup();
    }
    self.prev_round_max_send_ns = round_max_send_ns;
  }

  async fn run(&mut self, mut start_time_rx: Option<tokio::sync::oneshot::Receiver<Clock>>) {
    let sample_rate = self.sample_rate;
    let process_events_interval = (sample_rate / 30) as Clock;
    let mut dither_rng = SmallRng::from_rng(rand::thread_rng()).unwrap();

    if let Some(rx) = &mut start_time_rx {
      match rx.await {
        Ok(start_time) => {
          self.timestamp_shift = (0 as ClockDiff)
            .wrapping_sub_unsigned(start_time)
            .wrapping_sub_unsigned(self.send_latency_samples.try_into().unwrap());
        }
        Err(e) => {
          error!("unable to get start timestamp for ring buffer output: {e:?}");
          return;
        }
      }
    }

    let mut clock_attempts = 0u32; // Virgil patch: the first miss is normal at startup
    let now = loop {
      self.clock_recv.update();
      if let Some(clkovl) = self.clock_recv.get() {
        let had_clock = self.clock.is_ready(); // TODO simplify
        self.clock.update_overlay(*clkovl);
        if !had_clock {
          let now = self.now().unwrap();
          for flow in &mut self.flows.iter_mut().filter_map(|opt| opt.as_mut()) {
            flow.bootstrap_next_ts(now);
            flow.keep_alive(now as Clock, self.sample_rate);
          }
        }
      }
      let now_opt = self.now();
      if let Some(now) = now_opt {
        break now;
      } else {
        if clock_attempts > 0 {
          error!("clock unavailable, can't transmit. is the PTP daemon running? (@init)");
        }
        clock_attempts += 1;
        tokio::time::sleep(Duration::from_millis(if clock_attempts == 1 { 50 } else { 1000 })).await;
      }
    };
    let mut next_on_transfer = now as Clock;
    let mut next_process_events = now as Clock;
    drop(now);

    // Virgil patch: the thread wakes once per packet.
    let packet_ns = tx_max_fpp() as u64 * 1_000_000_000 / sample_rate.max(1) as u64;
    if let Err(e) = set_current_thread_realtime_period(81, packet_ns) {
      warn!("flows TX: could not raise the thread priority: {e:?}");
    }
    // Virgil patch: one cycle per wakeup, due one packet later.
    let mut work_interval = crate::util::os::work_interval::for_current_thread("flows TX");
    loop {
      let min_next_ts = self
        .flows
        .iter()
        .filter_map(|opt| opt.as_ref())
        .filter(|flow| !flow.expired.load(Ordering::Relaxed))
        .map(|&ref flow| flow.next_ts as Clock)
        .min_by(|&a, &b| wrapped_diff(a, b).cmp(&0));

      let sleep_until =
        [min_next_ts, if self.on_transfer.is_some() { Some(next_on_transfer) } else { None }]
          .into_iter()
          .filter_map(|opt| opt)
          .min_by(|&a, &b| wrapped_diff(a as Clock, b as Clock).cmp(&0));

      if self.clock_recv.update() {
        if let Some(ovl) = self.clock_recv.get() {
          self.clock.update_overlay(*ovl);
        }
      }
      let now = if let Some(now) = self.now() {
        now
      } else {
        error!("clock unavailable, can't transmit. is the PTP daemon running? (@get now)");
        tokio::time::sleep(Duration::from_secs(1)).await;
        continue;
      };

      let sleep_duration = sleep_until
        .and_then(|ts| self.clock.system_clock_duration_from_until(now as Clock, ts, sample_rate as u64))
        .unwrap_or(std::time::Duration::from_secs(20))
        .max(MIN_SLEEP);

      let command = if sleep_duration < SELECT_THRESHOLD {
        // on_transfer callback must be called to notify about transmission in previous iteration,
        // after updating current timestamp, before waiting
        let cur_ts_opt =
          min_next_ts.map(|n| n as usize).map(|n| if n == usize::MAX { usize::MAX - 1 } else { n });
        self
          .current_timestamp
          .store(cur_ts_opt.unwrap_or(usize::MAX), Ordering::SeqCst /*TODO: really needed?*/);
        self.on_transfer.as_ref().map(|transfer| (transfer.callback)());

        if let Some(w) = work_interval.as_mut() {
          w.end();
        }
        if !sleep_duration.is_zero() {
          // Virgil patch: how much later than asked the thread woke up.
          let slept_from = std::time::Instant::now();
          std::thread::sleep(sleep_duration);
          let over = slept_from.elapsed().saturating_sub(sleep_duration).as_nanos() as u64;
          super::tx_stats::oversleep(over);
          self.last_oversleep_ns = over;
        }
        if let Some(w) = work_interval.as_mut() {
          w.begin(packet_ns);
        }
        if let Some(now) = self.now() {
          // Virgil patch: if the media clock stepped backwards (e.g. when PTP
          // first locks to a Dante master), the next event time can lie far in
          // the future and commands (stop, add flow, set channels) would never
          // be processed again. Never wait longer than one interval.
          if wrapped_diff(next_process_events, now as Clock) > process_events_interval as ClockDiff {
            next_process_events = now as Clock;
          }
          let process_events = wrapped_diff(now as Clock, next_process_events) >= 0;
          self.transmit(&mut dither_rng, now, process_events);
          if process_events {
            next_process_events = (now as Clock).wrapping_add(process_events_interval);
            self.try_command()
          } else {
            Command::NoOp
          }
        } else {
          error!("clock unavailable, can't transmit. is the PTP daemon running? (@non-select)");
          self.try_command()
        }
      } else {
        // on_transfer callback must be called to notify about transmission in previous iteration,
        // after updating current timestamp, before waiting
        self.current_timestamp.store(usize::MAX, Ordering::SeqCst);
        self.on_transfer.as_ref().map(|transfer| (transfer.callback)());
        if let Some(w) = work_interval.as_mut() {
          w.end();
        }

        select! {
          recv_opt = self.commands_receiver.recv() => {
            recv_opt.unwrap_or(Command::Shutdown)
          },
          _ = tokio::time::sleep(sleep_duration.min(MAX_IDLE_SLEEP)) => {
            if let Some(now) = self.now() {
              self.transmit(&mut dither_rng, now, true);
            } else {
              error!("clock unavailable, can't transmit. is the PTP daemon running? (@select)");
            }
            Command::NoOp
          }
        }
      };

      let now_opt = if self.on_transfer.is_some() { self.now() } else { None };
      if let Some(transfer) = self.on_transfer.as_ref() {
        if let Some(now) = now_opt {
          if wrapped_diff(next_on_transfer, now as Clock) <= 0 {
            // TODO: /2 is a HACK
            next_on_transfer = next_on_transfer.wrapping_add(transfer.max_interval_samples / 2);
            let diff = wrapped_diff(next_on_transfer, now as Clock);
            if diff < 0 || diff > (transfer.max_interval_samples * 2).try_into().unwrap() {
              warn!("clock jumped, sanitizing next_on_transfer");
              next_on_transfer = (now as Clock).wrapping_add(transfer.max_interval_samples);
            }
          } else {
            next_on_transfer = (now as Clock).wrapping_add(transfer.max_interval_samples);
          }
        } else {
          error!(
            "clock unavailable, can't set next transfer notification time. is the PTP daemon running?"
          );
        }
      }

      match command {
        Command::Shutdown => {
          break;
        }
        Command::AddFlow {
          index,
          socket,
          channel_indices,
          fpp,
          bytes_per_sample,
          needs_keepalives,
          expired,
        } => {
          let mut flow = Flow {
            socket,
            channel_indices,
            next_ts: 0,
            fpp,
            bytes_per_sample,
            expires: if needs_keepalives { Some(0) } else { None },
            expired,
            running: false,
            extra_delay: extra_delay_frames(fpp),
          };
          if flow.extra_delay > 0 {
            info!(
              "flow index={index}: {fpp}-frame packets, sent {} frames after the usual send delay",
              flow.extra_delay
            );
          }
          if let Some(now) = self.now() {
            flow.bootstrap_next_ts(now);
            if needs_keepalives {
              flow.keep_alive(now as Clock, self.sample_rate);
            }
          }
          let previous = std::mem::replace(&mut self.flows[index], Some(flow));
          debug_assert!(previous.is_none());
        }
        Command::RemoveFlow { index } => {
          self.flows[index] = None; // TODO is freeing memory in realtime thread safe???
        }
        Command::SetChannels { index, channel_indices } => {
          let now_opt = self.now();
          let flow = self.flows[index].as_mut().unwrap();
          flow.channel_indices = channel_indices;
          if let Some(now) = now_opt {
            flow.keep_alive(now as Clock, self.sample_rate);
          }
          if flow.expired.load(Ordering::Relaxed) {
            info!("resuscitating expired flow index={index}");
            if let Some(now) = now_opt {
              flow.bootstrap_next_ts(now);
            }
            flow.expired.store(false, Ordering::Release);
          }
        }
        Command::NoOp => {}
      }
    }
  }
}

struct FlowData {
  cookie: u16,
  remote: SocketAddr,
  expired: Arc<AtomicBool>,
  fpp: usize,
  bytes_per_sample: usize,
  is_multicast: bool, // Virgil patch: a unicast request may not take over a multicast flow
}

#[derive(Debug)]
pub struct FlowInfo {
  pub rx_hostname: Option<String>,
  pub rx_flow_name: Option<String>,
  pub dst_addr: Ipv4Addr,
  pub dst_port: u16,
  pub local_channel_indices: Vec<Option<usize>>,
}

impl FlowInfo {
  fn is_multicast(&self) -> bool {
    self.rx_hostname.is_none() && self.rx_flow_name.is_none()
  }
}

pub struct FlowsTransmitter {
  self_info: Arc<DeviceInfo>,
  flow_seq_id: AtomicU32,
  flows: BTreeMap<u32, FlowData>,
  ip_port_to_id: BTreeMap<SocketAddr, u32>,
  commands_sender: mpsc::Sender<Command>,
  flows_info: Vec<Option<FlowInfo>>,
}

fn split_handle(h: FlowHandle) -> (u32, u16) {
  (u32::from_be_bytes(h[0..4].try_into().unwrap()), u16::from_be_bytes(h[4..6].try_into().unwrap()))
}

impl FlowsTransmitter {
  // Virgil patch: the transmit thread indexes channel buffers and the packet
  // buffer with these, so refuse what a remote request could make it overrun.
  fn check_flow_params(
    &self,
    channel_indices: &[Option<usize>],
    fpp: Option<usize>,
    bytes_per_sample: Option<usize>,
  ) -> Result<(), std::io::Error> {
    let invalid = |what: &str| {
      error!("refusing tx flow: {what}");
      Err(std::io::Error::from(std::io::ErrorKind::InvalidInput))
    };
    let n = channel_indices.len();
    if n == 0 || n > MAX_CHANNELS_IN_FLOW as usize {
      return invalid(&format!("{n} channels"));
    }
    if channel_indices.iter().flatten().any(|&ch| ch >= self.self_info.tx_channels.len()) {
      return invalid("channel number out of range");
    }
    if let Some(bps) = bytes_per_sample {
      if !(2..=4).contains(&bps) {
        return invalid(&format!("{bps} bytes per sample"));
      }
    }
    if let Some(fpp) = fpp {
      if fpp < FPP_MIN as usize || fpp > FPP_MAX as usize {
        return invalid(&format!("{fpp} frames per packet"));
      }
      // Virgil patch: longer packets than tx_max_fpp go out later (by the
      // extra frames), so they reach the receiver after Virgil's transmit
      // latency. Accept them while that stays within half the latency Virgil
      // advertises to receivers (they buffer at least that much). Receivers
      // that learned a longer packet size (e.g. before a switch to the LowLat
      // preset) keep asking for it for a minute or more; refusing them left
      // the subscription red that long.
      let extra_ns = extra_delay_frames(fpp) as u64 * 1_000_000_000 / self.self_info.sample_rate.max(1) as u64;
      let budget_ns = long_packet_budget_ns(fpp, self.self_info.latency_ns as u64);
      if extra_ns > budget_ns {
        return invalid(&format!(
          "{fpp} frames per packet: {} more than the {} this device sends, which would arrive {} us late (at most {} us)",
          extra_delay_frames(fpp),
          tx_max_fpp(),
          extra_ns / 1000,
          budget_ns / 1000
        ));
      }
    }
    if let (Some(fpp), Some(bps)) = (fpp, bytes_per_sample) {
      if 9 + n * bps * fpp > MTU {
        return invalid(&format!("{n} channels x {fpp} frames does not fit a packet"));
      }
    }
    Ok(())
  }

  async fn run<P: ProxyToSamplesBuffer>(
    rx: mpsc::Receiver<Command>,
    tx_source_bit_depth: u8,
    clock_recv: RealTimeBoxReceiver<Option<ClockOverlay>>,
    sample_rate: u32,
    latency_ns: usize,
    timestamp_offset_ns: i64,
    max_lag_samples: usize,
    channels_outputs: Vec<RBOutput<Sample, P>>,
    start_time_rx: Option<tokio::sync::oneshot::Receiver<Clock>>,
    current_timestamp: Arc<AtomicUsize>,
    on_transfer: Option<TransferNotifier>,
  ) {
    let latency: u32 = (latency_ns as u64 * sample_rate as u64 / 1_000_000_000u64).try_into().unwrap();
    let mut internal = FlowsTransmitterInternal {
      commands_receiver: rx,
      clock_recv,
      sample_rate,
      flows: (0..MAX_FLOWS).map(|_| None).collect_vec(),
      clock: MediaClock::new(false /* TODO */),
      channels_sources: channels_outputs,
      send_latency_samples: latency.try_into().unwrap(), // TODO in ALSA plugin should be 0, the more the worse because aplay wants to fill the whole buffer
      max_lag_samples,
      timestamp_shift: (0 as ClockDiff).wrapping_sub_unsigned(latency.try_into().unwrap()),
      tx_source_bit_depth,
      clock_offset_samples: (timestamp_offset_ns * sample_rate as i64 / 1_000_000_000i64)
        .try_into()
        .unwrap(),
      current_timestamp,
      on_transfer,
      lag_log_quiet_until: None,
      lag_logs_suppressed: 0,
      send_log_quiet_until: None,
      send_logs_suppressed: 0,
      prev_round_max_send_ns: 0,
      last_oversleep_ns: 0,
    };
    internal.run(start_time_rx).await;
  }
  pub fn start<P: ProxyToSamplesBuffer + Send + Sync + 'static>(
    self_info: Arc<DeviceInfo>,
    tx_latency_ns: usize,
    tx_send_delay_ns: usize,
    tx_timestamp_offset_ns: i64,
    tx_source_bit_depth: u8,
    clock_recv: RealTimeBoxReceiver<Option<ClockOverlay>>,
    channels_outputs: Vec<RBOutput<Sample, P>>,
    start_time_rx: Option<tokio::sync::oneshot::Receiver<Clock>>,
    current_timestamp: Arc<AtomicUsize>,
    on_transfer: Option<TransferNotifier>,
  ) -> (Self, JoinHandle<()>) {
    let (tx, rx) = mpsc::channel(100);
    let tx1 = tx.clone();
    let srate = self_info.sample_rate;
    // TODO dehardcode latency_ns
    let thread_join = run_future_in_new_thread("flows TX", move || {
      Self::run(
        rx,
        tx_source_bit_depth,
        clock_recv,
        srate,
        tx_send_delay_ns, // Virgil patch: was hardcoded 0
        tx_timestamp_offset_ns,
        // we set max_lag_samples to tx latency because it doesn't make sense to send samples older than that
        (tx_latency_ns as u64 * srate as u64 / 1_000_000_000u64).try_into().unwrap(),
        channels_outputs,
        start_time_rx,
        current_timestamp,
        on_transfer,
      )
      .boxed_local()
    });
    return (
      Self {
        commands_sender: tx,
        self_info: self_info.clone(),
        flow_seq_id: 0.into(),
        flows: BTreeMap::new(),
        ip_port_to_id: BTreeMap::new(),
        flows_info: (0..MAX_FLOWS).map(|_| None).collect_vec(),
      },
      thread_join,
    );
  }
  pub async fn shutdown(&self) {
    self.commands_sender.send(Command::Shutdown).await.log_and_forget();
  }

  pub fn destination_exists(&self, dst_addr: Ipv4Addr, dst_port: u16) -> bool {
    let socket_addr = SocketAddr::new(IpAddr::V4(dst_addr), dst_port);
    self.ip_port_to_id.contains_key(&socket_addr)
  }
  pub async fn add_flow(
    &mut self,
    flow_info: FlowInfo,
    fpp: usize,
    bytes_per_sample: usize,
    requested_flow_index: Option<u32>,
    is_multicast: bool,
  ) -> Result<(usize, FlowHandle), std::io::Error> {
    self.check_flow_params(&flow_info.local_channel_indices, Some(fpp), Some(bytes_per_sample))?;
    let channel_indices = flow_info.local_channel_indices.clone();
    let dst_addr = SocketAddr::new(IpAddr::V4(flow_info.dst_addr), flow_info.dst_port);
    let mut existing_index = self.ip_port_to_id.get(&dst_addr).copied();
    if let Some(flow_index) = existing_index {
      // Virgil patch: a request for an existing destination may only reuse a
      // flow of the same kind, and one with another format is re-created
      // (the transmit thread's packet layout depends on fpp and sample size).
      let existing = self.flows.get(&flow_index).unwrap();
      if existing.is_multicast != is_multicast {
        error!("refusing tx flow: destination {dst_addr} is used by a flow of another kind");
        return Err(std::io::Error::from(std::io::ErrorKind::ResourceBusy));
      }
      if existing.fpp != fpp || existing.bytes_per_sample != bytes_per_sample {
        warn!("got add flow request for existing destination {dst_addr} with another format, re-creating it");
        self.remove_flow_internal(flow_index).await?;
        existing_index = None;
      }
    }
    let (flow_index, cookie) = match existing_index {
      None => {
        self.scan_expired().await;
        let mut counter = 0;
        let flow_index = loop {
          let flow_index = requested_flow_index
            .unwrap_or_else(|| self.flow_seq_id.fetch_add(1, atomic::Ordering::AcqRel) % MAX_FLOWS);
          if !self.flows.contains_key(&flow_index) {
            if requested_flow_index.is_some() && self.flows_info[flow_index as usize].is_some() {
              error!("requested flow index which is reserved: {flow_index}");
              return Err(std::io::Error::from(std::io::ErrorKind::ResourceBusy));
            } else {
              break flow_index;
            }
          }
          if requested_flow_index.is_some() {
            error!("requested flow index which is already in use: {flow_index}");
            return Err(std::io::Error::from(std::io::ErrorKind::ResourceBusy));
          }
          counter += 1;
          if counter > MAX_FLOWS {
            error!("ran out of flows! {MAX_FLOWS}");
            return Err(std::io::Error::from(std::io::ErrorKind::OutOfMemory));
          }
        };
        let flow = FlowData {
          cookie: thread_rng().gen(),
          remote: dst_addr.clone(),
          // we're adding multicast flow as 'expired' to give it grace period for multicast address collission detection
          expired: Arc::new(AtomicBool::new(is_multicast)),
          fpp,
          bytes_per_sample,
          is_multicast,
        };

        let socket = UdpSocket::bind(SocketAddr::new(IpAddr::V4(self.self_info.ip_address), 0))?;
        socket.connect(dst_addr)?;
        socket.set_nonblocking(true)?;
        // Virgil patch: on Windows an ICMP "port unreachable" from a gone
        // receiver would otherwise fail later sends with WSAECONNRESET.
        crate::net_utils::tune_flow_socket(&socket, None);
        crate::net_utils::mark_audio_socket(&socket);
        // Virgil patch: room for the burst after a late wakeup (see
        // FLOW_TX_SOCKET_BUFFER_BYTES); packets that did not fit were dropped.
        crate::net_utils::enlarge_send_buffer(&socket);
        //socket.set_read_timeout(Some(Duration::from_micros(1)))?;

        self
          .commands_sender
          .send(Command::AddFlow {
            index: flow_index as usize,
            socket,
            channel_indices: channel_indices.clone(),
            fpp,
            bytes_per_sample,
            needs_keepalives: !is_multicast,
            expired: flow.expired.clone(),
          })
          .await
          .map_err(|_| std::io::Error::from(std::io::ErrorKind::BrokenPipe))?;

        let cookie = flow.cookie;
        self.flows.insert(flow_index, flow);
        (flow_index, cookie)
      }
      Some(flow_index) => {
        warn!("got add flow request for already existing flow, setting channels instead");
        let existing = self.flows.get(&flow_index).unwrap();
        self.check_flow_params(&channel_indices, Some(existing.fpp), Some(existing.bytes_per_sample))?;
        self
          .commands_sender
          .send(Command::SetChannels {
            index: flow_index as usize,
            channel_indices: channel_indices.clone(),
          })
          .await
          .map_err(|_| std::io::Error::from(std::io::ErrorKind::BrokenPipe))?; // Virgil patch: was unwrap
        (flow_index, self.flows.get(&flow_index).unwrap().cookie)
      }
    };

    self.ip_port_to_id.insert(dst_addr, flow_index);

    let mut flow_handle = [0u8; 6];
    flow_handle[0..4].copy_from_slice(&flow_index.to_be_bytes());
    flow_handle[4..6].copy_from_slice(&cookie.to_be_bytes());

    self.flows_info[flow_index as usize] = Some(flow_info);

    Ok((flow_index as usize, flow_handle))
  }
  pub fn activate_multicast_flow(&mut self, flow_index: u32) {
    // this is called for multicast flows after grace period
    // Virgil patch: the flow may be gone (its re-add after a conflict failed)
    match self.flows.get(&flow_index) {
      Some(f) => f.expired.store(false, Ordering::Release),
      None => error!("multicast flow index {flow_index} vanished before activation"),
    }
  }
  pub fn random_multicast_destination(&self) -> (Ipv4Addr, u16) {
    loop {
      let port = MEDIA_PORT;
      let ip = Ipv4Addr::new(239, 255, thread_rng().gen(), thread_rng().gen());
      if !self.destination_exists(ip, port) {
        return (ip, port);
      }
    }
  }

  fn get_flow(&self, handle: FlowHandle) -> Option<(u32, &FlowData)> {
    let (id, cookie) = split_handle(handle);
    self.flows.get(&id).filter(|flow| flow.cookie == cookie).map(|flow| (id, flow))
  }
  async fn remove_flow_internal(&mut self, index: u32) -> Result<(), std::io::Error> {
    if let Some(flow) = self.flows.remove(&index) {
      self.ip_port_to_id.remove(&flow.remote);
    }
    self.flows_info[index as usize] = None;
    // Virgil patch: a gone transmit thread is an error, not a panic
    self
      .commands_sender
      .send(Command::RemoveFlow { index: index as usize })
      .await
      .map_err(|_| std::io::Error::from(std::io::ErrorKind::BrokenPipe))
  }
  pub async fn remove_flow(&mut self, handle: FlowHandle) -> Result<usize, std::io::Error> {
    if let Some((id, _)) = self.get_flow(handle) {
      self.remove_flow_internal(id).await?;
      Ok(id as usize)
    } else {
      Err(std::io::Error::from(std::io::ErrorKind::NotFound))
    }
  }
  pub async fn remove_multicast_flow(&mut self, index: u32) -> Result<(), std::io::Error> {
    if let Some(Some(info)) = self.flows_info.get(index as usize).as_ref() {
      if info.rx_flow_name.is_none() && info.rx_hostname.is_none() {
        self.remove_flow_internal(index).await
      } else {
        error!("trying to remove non-multicast flow which can be only managed using a handle");
        Err(std::io::Error::from(std::io::ErrorKind::PermissionDenied))
      }
    } else {
      Err(std::io::Error::from(std::io::ErrorKind::NotFound))
    }
  }
  pub async fn set_channels(
    &mut self,
    handle: FlowHandle,
    channel_indices: impl IntoIterator<Item = Option<usize>>,
  ) -> Result<usize, std::io::Error> {
    if let Some((index, _)) = self.get_flow(handle) {
      let channel_indices = channel_indices.into_iter().collect_vec();
      let (fpp, bps) = match &self.flows.get(&index) {
        Some(f) => (Some(f.fpp), Some(f.bytes_per_sample)),
        None => (None, None),
      };
      self.check_flow_params(&channel_indices, fpp, bps)?;
      self
        .commands_sender
        .send(Command::SetChannels { index: index as usize, channel_indices: channel_indices.clone() })
        .await
        .map_err(|_| std::io::Error::from(std::io::ErrorKind::BrokenPipe))?; // Virgil patch: was unwrap

      self.flows_info[index as usize].as_mut().unwrap().local_channel_indices = channel_indices;
      Ok(index as usize)
    } else {
      Err(std::io::Error::from(std::io::ErrorKind::NotFound))
    }
  }
  async fn scan_expired(&mut self) {
    let expired_ids: Vec<u32> = self
      .flows
      .iter()
      .filter_map(|(index, flow)| {
        if flow.expired.load(Ordering::Acquire)
          && !self.flows_info[*index as usize].as_ref().unwrap().is_multicast()
        {
          info!("removing expired flow (internal id {index}) dst {}", flow.remote);
          Some(*index)
        } else {
          None
        }
      })
      .collect_vec();
    for id in expired_ids {
      self.remove_flow_internal(id).await.log_and_forget();
    }
  }
  pub fn is_empty(&self) -> bool {
    self.flows.is_empty()
  }
  pub fn get_flows_info(&self) -> &Vec<Option<FlowInfo>> {
    &self.flows_info
  }
}

#[cfg(test)]
mod tests {
  use super::late_skip_samples;

  #[test]
  fn late_cause_names_the_slow_call() {
    use super::late_cause;
    assert!(late_cause(6_500_000, 100_000).starts_with("(cause: send() blocked 6.5 ms"));
    assert!(late_cause(200_000, 4_000_000).starts_with("(cause: the thread woke 4.0 ms late"));
    assert!(late_cause(200_000, 300_000).starts_with("(cause unclear"));
    // both slow: the longer one is named
    assert!(late_cause(2_000_000, 5_000_000).starts_with("(cause: the thread woke 5.0 ms late"));
  }

  #[test]
  fn first_send_ts_without_delay_is_next_packet_boundary() {
    use super::first_send_ts;
    assert_eq!(first_send_ts(100, 16, 0), 112);
    assert_eq!(first_send_ts(112, 16, 0), 128); // as Inferno: strictly after now
  }

  #[test]
  fn first_send_ts_with_delay_keeps_frames_on_boundaries() {
    use super::first_send_ts;
    // 32-frame packets sent 16 frames late: frames start at 96, sent at 112.
    let ts = first_send_ts(100, 32, 16);
    assert_eq!(ts, 112);
    assert_eq!((ts - 16) % 32, 0);
    assert!(ts > 100);
    for now in 0..200u64 {
      let ts = first_send_ts(now, 32, 16);
      assert_eq!((ts - 16) % 32, 0, "now {now}");
      assert!(ts > now && ts <= now + 32, "now {now} ts {ts}");
    }
  }

  #[test]
  fn long_packets_from_virtual_soundcard_fit_the_budget() {
    use super::long_packet_budget_ns;
    // DVS asks for 60 frames while we send 16 at 1 ms receive latency: 916 us late.
    assert!(long_packet_budget_ns(60, 1_000_000) >= 916_666);
    // A receiver following our advertisement keeps the tight limit.
    assert_eq!(long_packet_budget_ns(32, 1_000_000), 500_000);
    assert_eq!(long_packet_budget_ns(32, 10_000_000), 2_000_000);
  }

  #[test]
  fn tx_max_fpp_is_clamped_and_resets() {
    use super::{set_tx_max_fpp, tx_max_fpp, FPP_MAX_ADVERTISED, FPP_MIN};
    set_tx_max_fpp(16);
    assert_eq!(tx_max_fpp(), 16);
    set_tx_max_fpp(1);
    assert_eq!(tx_max_fpp(), FPP_MIN);
    set_tx_max_fpp(200);
    assert_eq!(tx_max_fpp(), FPP_MAX_ADVERTISED);
    set_tx_max_fpp(0);
    assert_eq!(tx_max_fpp(), FPP_MAX_ADVERTISED);
  }

  #[test]
  fn late_wakeup_skips_only_beyond_max_lag() {
    // fpp 16, max lag 48 (1 ms at 48 kHz)
    assert_eq!(late_skip_samples(49, 48, 16), 16); // 1 sample over: one packet
    assert_eq!(late_skip_samples(64, 48, 16), 16);
    assert_eq!(late_skip_samples(65, 48, 16), 32);
    assert_eq!(late_skip_samples(48, 48, 16), 0);
    assert_eq!(late_skip_samples(-5, 48, 16), 0);
    // what is left of the backlog is never older than max lag, and whole
    // packets are skipped (the flow keeps its phase)
    for fpp in [2usize, 16, 32, 64, 256] {
      for max_lag in [0usize, 24, 48, 96, 480] {
        for lag in (max_lag as isize + 1)..(max_lag as isize + 3 * fpp as isize) {
          let skip = late_skip_samples(lag, max_lag, fpp);
          assert_eq!(skip % fpp, 0);
          assert!(lag - skip as isize <= max_lag as isize);
          assert!(lag - skip as isize > max_lag as isize - fpp as isize);
        }
      }
    }
  }
}
