#include "pretend_car_stream.h"

#include <QThread>
#include <cmath>
#include <random>
#include <vector>

#include "common/timing.h"

namespace {

struct Frame {
  uint32_t address;
  std::vector<uint8_t> data;
};

uint8_t checksum(const std::vector<uint8_t>& d) {
  uint8_t s = 0;
  for (size_t i = 0; i + 1 < d.size(); ++i) s += d[i];
  return s ^ 0xFF;
}

}  // namespace

void PretendCarStream::streamThread() {
  constexpr double kCycle = 0.01;  // one round of frames every 10 ms
  std::mt19937 rnd(7);
  uint64_t next_ns = nanos_since_boot();
  uint32_t tick = 0;
  double drive = 0.0;  // seconds of driving so far; this clock stops during a hunt or a guided capture

  while (!QThread::currentThread()->isInterruptionRequested()) {
    const uint64_t now_ns = nanos_since_boot();
    if (now_ns < next_ns) {
      QThread::usleep(std::min<uint64_t>(2000, (next_ns - now_ns) / 1000));
      continue;
    }
    next_ns += kCycle * 1e9;
    ++tick;

    const HuntPhase hunt = huntPhase();
    if (hunt == HuntPhase::Idle && guidedAction() == 0) drive += kCycle;
    const double watching = (now_ns - huntStartedNs()) / 1e9;
    const bool brake =
        (hunt == HuntPhase::Watch && watching >= 2.0 && std::fmod(watching - 2.0, 5.0) < 2.0) || guidedAction() == 2;

    const int steer = std::lround(4000 * std::sin(drive * 0.7));  // 0.1 degree
    const int rate = std::lround(1500 * std::cos(drive * 0.7));
    const int speed = std::lround(900 + 600 * std::sin(drive * 0.11));  // 0.01 km/h
    const int torque = std::lround(800 * std::sin(drive * 1.9)) & 0x0FFF;
    const uint8_t counter = tick & 0x0F;

    std::vector<Frame> frames;
    // Steering angle and rate, signed big-endian, with a counter and a checksum: 100 Hz
    {
      std::vector<uint8_t> d = {uint8_t(0x40 | counter),
                                uint8_t((steer >> 8) & 0xFF),
                                uint8_t(steer & 0xFF),
                                uint8_t((rate >> 8) & 0xFF),
                                uint8_t(rate & 0xFF),
                                0x00,
                                0x00,
                                0x00};
      d[7] = checksum(d);
      frames.push_back({0x0C8, d});
    }
    // Brake switch in byte 4, bit 0, next to the accelerator (0 while parked): 100 Hz
    frames.push_back({0x1C0, {0x00, 0x00, counter, 0x00, uint8_t(0x10 | (brake ? 1 : 0)), 0x00, 0x00, 0x00}});
    // Wheel speeds, little-endian: 50 Hz
    if (tick % 2 == 0) {
      std::vector<uint8_t> d;
      for (int k = 0; k < 4; ++k) {
        const int v = speed + std::lround(6 * std::sin(drive * 3 + k));
        d.push_back(v & 0xFF);
        d.push_back((v >> 8) & 0xFF);
      }
      frames.push_back({0x1A0, d});
    }
    // Torque request, 12 bits across a byte boundary: 50 Hz
    if (tick % 2 == 1) {
      frames.push_back({0x2E4, {uint8_t(0xA0 | (torque >> 8)), uint8_t(torque & 0xFF), uint8_t(tick * 3), 0xFF}});
    }
    // Messages that only count (4-bit counters, so a short baseline sees every bit move), or carry noise
    if (tick % 4 == 0) frames.push_back({0x130, {0x12, uint8_t((tick / 4) & 0x0F), 0x00, 0x7F, 0x00, 0x00}});
    if (tick % 5 == 0) frames.push_back({0x165, {0x00, 0x00, 0x08, uint8_t(rnd() & 0xFF), 0x00, 0x00, 0x00, 0x00}});
    if (tick % 10 == 0)
      frames.push_back({0x260, {0x01, 0x02, uint8_t((tick / 10) & 0x0F), 0x04, 0x05, 0x06, 0x07, 0x08}});
    if (tick % 10 == 5) frames.push_back({0x3B0, {0x55, 0x00, 0x00, 0x00, uint8_t(0x30 | ((tick / 10) & 0x0F))}});
    if (tick % 20 == 0) frames.push_back({0x4A0, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}});

    MessageBuilder msg;
    auto evt = msg.initEvent();
    auto can = evt.initCan(frames.size());
    for (size_t i = 0; i < frames.size(); ++i) {
      can[i].setAddress(frames[i].address);
      can[i].setSrc(0);
      can[i].setDat(kj::arrayPtr(frames[i].data.data(), frames[i].data.size()));
    }
    handleEvent(capnp::messageToFlatArray(msg));
  }
}
