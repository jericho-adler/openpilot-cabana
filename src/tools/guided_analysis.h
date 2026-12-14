#pragma once

#include <QString>
#include <tuple>
#include <utility>
#include <vector>

#include "core/dbc/dbc_signal.h"
#include "core/streams/abstract_stream.h"

// Guided Capture: find what in a recording follows its steps.
namespace guided {

struct Step {
  double start = 0;  // stream seconds
  double end = 0;
  bool is_do = false;  // the action was happening ("do"), or not ("rest")
};

struct Candidate {
  enum Kind { Switch, Blink, Value };
  MessageId id;
  Kind kind = Switch;
  int start = 0;  // first bit, counted from the most significant bit of byte 0
  int size = 1;
  bool is_signed = false;
  double score = 0;  // 0..1
  QString evidence;
  std::vector<std::pair<double, double>> trace;  // (seconds from the start of the capture, raw value)

  QString bitsText() const;
  // As a big-endian (Motorola) DBC signal, which is how the bits were read.
  dbc::Signal toSignal(const QString& name) const;
};

struct Result {
  QString error;
  std::vector<Candidate> candidates;                    // best first, at most 12
  std::vector<std::tuple<double, double, bool>> steps;  // (from, to, is_do) in seconds from the start of the capture
  int messages = 0;                                     // how many messages were seen in every step
};

// Every message is sampled at 20 Hz and each sample is put in the step it fell in, skipping the
// first 0.8 s of each step while people react. A match has to hold in EVERY step, not just on
// average, which keeps chance coincidences out. Three kinds are scored from 0 to 1:
//   switch: one bit that is set in every "do" step and clear in every "rest" step (or the other way round)
//   blink:  one bit that toggles in every "do" step and never in a "rest" step (indicator lamps)
//   value:  an 8-16 bit number that moves away from its "rest" level in every "do" step, without jumping about
Result analyse(const AbstractStream* stream, const std::vector<Step>& steps);

}  // namespace guided
