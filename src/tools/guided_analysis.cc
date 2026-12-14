#include "tools/guided_analysis.h"

#include <QObject>
#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <set>

namespace guided {

namespace {

constexpr double kRate = 20.0;     // samples per second kept per message
constexpr double kReaction = 0.8;  // seconds at the start of each step that are not used
constexpr size_t kMaxCandidates = 12;

struct Sample {
  double t;
  const uint8_t* data;
  int step;
};

// size bits from start (counted from the most significant bit of byte 0), most significant first; size <= 16
int64_t field(const uint8_t* data, int start, int size, bool is_signed, const std::set<int>* skip = nullptr) {
  const int first = start >> 3, last = (start + size - 1) >> 3;
  uint32_t w = 0;
  for (int b = first; b <= last; ++b) w = (w << 8) | data[b];
  uint64_t v = (w >> ((last + 1) * 8 - (start + size))) & ((1u << size) - 1);
  if (skip) {
    for (int bit : *skip) {
      if (bit >= start && bit < start + size) v &= ~(uint64_t(1) << (start + size - 1 - bit));
    }
  }
  if (is_signed && size > 0 && ((v >> (size - 1)) & 1)) return static_cast<int64_t>(v) - (int64_t(1) << size);
  return static_cast<int64_t>(v);
}

inline bool bitAt(const uint8_t* data, int bit) { return (data[bit >> 3] >> (7 - (bit & 7))) & 1; }

double median(std::vector<double> v) {
  if (v.empty()) return 0;
  auto mid = v.begin() + v.size() / 2;
  std::nth_element(v.begin(), mid, v.end());
  return *mid;
}

// How far every "do" step sits from the rest level, in units of the rest spread. Medians, not means:
// the start of each step still holds the last one's movement (the wheel coming back to centre),
// and that should not count as the level.
struct Separation {
  double rest_level = 0, rest_spread = 0, sep = 0;
  std::vector<double> do_levels;
};
Separation separation(const std::vector<std::vector<double>>& by, const std::vector<int>& do_steps,
                      const std::vector<int>& rest_steps, double rng) {
  Separation s;
  std::vector<double> rest;
  for (int i : rest_steps) rest.insert(rest.end(), by[i].begin(), by[i].end());
  s.rest_level = median(rest);
  for (double& v : rest) v = std::abs(v - s.rest_level);
  s.rest_spread = 1.4826 * median(rest);  // the median absolute deviation, scaled to a standard deviation
  s.sep = std::numeric_limits<double>::max();
  for (int i : do_steps) {
    s.do_levels.push_back(median(by[i]));
    s.sep = std::min(s.sep, std::abs(s.do_levels.back() - s.rest_level) / (s.rest_spread + rng * 0.02));
  }
  return s;
}

}  // namespace

QString Candidate::bitsText() const {
  const int first_byte = start / 8, last_byte = (start + size - 1) / 8;
  if (size == 1) return QObject::tr("byte %1, bit %2").arg(first_byte).arg(7 - start % 8);
  QString where = first_byte == last_byte ? QObject::tr("byte %1").arg(first_byte)
                                          : QObject::tr("bytes %1–%2").arg(first_byte).arg(last_byte);
  return QObject::tr("%1, %2 bits%3").arg(where).arg(size).arg(is_signed ? QObject::tr(", signed") : "");
}

dbc::Signal Candidate::toSignal(const QString& name) const {
  dbc::Signal sig;
  sig.name = name;
  sig.start_bit = dbc::Signal::flipBitPos(start);  // the most significant bit, as Cabana numbers bits
  sig.size = size;
  sig.is_little_endian = false;
  sig.is_signed = is_signed;
  return sig;
}

Result analyse(const AbstractStream* stream, const std::vector<Step>& in_steps) {
  Result res;

  struct Phase {
    double a, z;
    bool is_do;
  };
  std::vector<Phase> phases;
  for (const auto& st : in_steps) {
    if (st.end - st.start > kReaction) phases.push_back({st.start + kReaction, st.end, st.is_do});
  }
  std::sort(phases.begin(), phases.end(), [](const Phase& x, const Phase& y) { return x.a < y.a; });
  std::vector<int> do_steps, rest_steps;
  for (int i = 0; i < (int)phases.size(); ++i) (phases[i].is_do ? do_steps : rest_steps).push_back(i);
  if (do_steps.empty() || rest_steps.empty()) {
    res.error = QObject::tr("The capture needs both \"do\" and \"rest\" steps.");
    return res;
  }
  const double t_first = phases.front().a - kReaction, t_last = phases.back().z;
  for (const auto& p : phases) res.steps.emplace_back(p.a - kReaction - t_first, p.z - t_first, p.is_do);

  auto step_of = [&](double t) {
    for (int i = 0; i < (int)phases.size(); ++i) {
      if (phases[i].a <= t && t < phases[i].z) return i;
    }
    return -1;
  };

  const int nsteps = phases.size();
  std::vector<Candidate> found;
  std::map<MessageId, std::pair<int, std::vector<Sample>>> series;  // id -> (bytes, samples)

  for (const auto& [id, events] : stream->eventsMap()) {
    auto [first, last] = stream->eventsInRange(id, std::make_pair(t_first, t_last));
    if (first == last) continue;
    const int size = (*first)->size;
    std::vector<Sample> rows;
    double next = 0;
    for (auto it = first; it != last; ++it) {
      const CanEvent* e = *it;
      if (e->size != size) continue;
      const double t = stream->toSeconds(e->mono_ns);
      if (t < next) continue;
      next = t + 1.0 / kRate;
      const int i = step_of(t);
      if (i >= 0) rows.push_back({t, e->dat, i});
    }
    std::vector<int> per_step(nsteps, 0);
    for (const auto& r : rows) per_step[r.step]++;
    // every step must be seen, or nothing can be checked
    if (size > 0 && std::all_of(per_step.begin(), per_step.end(), [](int c) { return c >= 3; })) {
      series[id] = {size, std::move(rows)};
    }
  }
  res.messages = series.size();

  for (const auto& [id, entry] : series) {
    const auto& [size, rows] = entry;
    const int nbits = size * 8;
    std::vector<int> n(nsteps, 0);
    std::vector<std::vector<int>> ones(nsteps, std::vector<int>(nbits, 0)), flips(nsteps, std::vector<int>(nbits, 0));
    const Sample* prev = nullptr;
    for (const auto& r : rows) {
      n[r.step]++;
      for (int b = 0; b < nbits; ++b) {
        ones[r.step][b] += bitAt(r.data, b);
        if (prev && prev->step == r.step && bitAt(prev->data, b) != bitAt(r.data, b)) flips[r.step][b]++;
      }
      prev = &r;
    }
    std::set<int> busy;
    for (int i = 0; i < nsteps; ++i) {
      for (int b = 0; b < nbits; ++b) {
        if (ones[i][b] || flips[i][b]) busy.insert(b);
      }
    }

    // How well one bit works as a switch: > 0.6 is a match (see below)
    auto switch_score = [&](int bit, bool set_when_doing) {
      if (!std::all_of(rest_steps.begin(), rest_steps.end(), [&](int i) { return flips[i][bit] == 0; })) return 0.0;
      double min_hi = 1, max_lo = 0;
      for (int i : set_when_doing ? do_steps : rest_steps) min_hi = std::min(min_hi, double(ones[i][bit]) / n[i]);
      for (int i : set_when_doing ? rest_steps : do_steps) max_lo = std::max(max_lo, double(ones[i][bit]) / n[i]);
      return min_hi - max_lo;
    };
    auto blinks = [&](int bit) {
      return std::all_of(rest_steps.begin(), rest_steps.end(), [&](int i) { return flips[i][bit] == 0; }) &&
             std::all_of(do_steps.begin(), do_steps.end(), [&](int i) {
               const double p = double(ones[i][bit]) / n[i];
               return flips[i][bit] >= 2 && p >= 0.15 && p <= 0.85;
             });
    };
    std::set<int> flag_bits;  // bits that are a switch or a blinking lamp on their own
    for (int b : busy) {
      if (switch_score(b, true) > 0.6 || switch_score(b, false) > 0.6 || blinks(b)) flag_bits.insert(b);
    }

    // values first, so single bits inside a value are not reported again on their own. A byte is
    // tried when one of its bits sits differently in every "do" step than at rest. (Counting changes
    // would miss a wheel turned and then held: it changes less within its "do" steps than sensor
    // noise does at rest.) Counters and noise look the same either way and are skipped.
    std::vector<double> rest_p(nbits, 0.0);
    int rest_n = 0;
    for (int i : rest_steps) {
      for (int b = 0; b < nbits; ++b) rest_p[b] += ones[i][b];
      rest_n += n[i];
    }
    std::set<int> moving;
    for (int b : busy) {
      double shift = 1.0;
      for (int i : do_steps) shift = std::min(shift, std::abs(double(ones[i][b]) / n[i] - rest_p[b] / rest_n));
      if (shift >= 0.2) moving.insert(b >> 3);
    }
    std::vector<Candidate> values;
    std::vector<std::vector<double>> by(nsteps);
    std::vector<double> seq;
    seq.reserve(rows.size());
    for (int B : moving) {
      std::optional<Candidate> best;
      for (int start = std::max(0, (B - 1) * 8); start < std::min(nbits, B * 8 + 8); ++start) {
        for (int len = 8; len <= 16; ++len) {
          if (start + len > nbits || start + len <= B * 8 || start > B * 8 + 7) continue;
          for (bool is_signed : {false, true}) {
            for (auto& v : by) v.clear();
            seq.clear();
            for (const auto& r : rows) {
              const double v = field(r.data, start, len, is_signed);
              by[r.step].push_back(v);
              seq.push_back(v);
            }
            const auto [lo, hi] = std::minmax_element(seq.begin(), seq.end());
            const double rng = *hi - *lo;
            if (rng == 0) continue;
            const Separation sp = separation(by, do_steps, rest_steps, rng);
            int moves = 0, jumps = 0;
            for (size_t k = 1; k < seq.size(); ++k) {
              if (seq[k] != seq[k - 1]) moves++;
              if (std::abs(seq[k] - seq[k - 1]) > rng / 2) jumps++;
            }
            double score = std::min(1.0, sp.sep / 5) * (1 - std::min(1.0, 4.0 * jumps / std::max(moves, 1))) *
                           (sp.rest_spread < rng * 0.25 ? 1.0 : 0.5);
            // A switch or a lamp next to something that moves (a counter) can look like a value. If the
            // field stops telling "do" from "rest" once those bits are taken out, it is them, not a value.
            if (score > 0.4 &&
                std::any_of(flag_bits.begin(), flag_bits.end(), [&](int b) { return b >= start && b < start + len; })) {
              std::vector<std::vector<double>> without(nsteps);
              for (const auto& r : rows) without[r.step].push_back(field(r.data, start, len, is_signed, &flag_bits));
              if (separation(without, do_steps, rest_steps, rng).sep / 5 < 0.5) score = 0;
            }
            if (score > 0.4 &&
                (!best || score > best->score + 1e-9 || (std::abs(score - best->score) < 1e-9 && len > best->size))) {
              QStringList at_do;
              for (double v : sp.do_levels) at_do << QString::number(v, 'f', 0);
              best = Candidate{.id = id,
                               .kind = Candidate::Value,
                               .start = start,
                               .size = len,
                               .is_signed = is_signed,
                               .score = std::round(score * 1000) / 1000,
                               .evidence = QObject::tr("about %1 at rest, %2 in the \"do\" steps")
                                               .arg(QString::number(sp.rest_level, 'f', 0), at_do.join(", "))};
            }
          }
        }
      }
      if (best) values.push_back(*best);
    }
    std::sort(values.begin(), values.end(), [](const Candidate& a, const Candidate& b) { return a.score > b.score; });
    std::vector<Candidate> kept;
    for (const auto& v : values) {  // overlapping fields: keep the better one
      const bool overlaps = std::any_of(kept.begin(), kept.end(), [&](const Candidate& k) {
        return v.start < k.start + k.size && k.start < v.start + v.size;
      });
      if (!overlaps) kept.push_back(v);
    }
    std::set<int> inside;
    for (const auto& k : kept) {
      for (int b = k.start; b < k.start + k.size; ++b) inside.insert(b);
    }
    found.insert(found.end(), kept.begin(), kept.end());

    for (int bit : busy) {
      if (inside.count(bit)) continue;
      std::vector<double> p(nsteps);
      for (int i = 0; i < nsteps; ++i) p[i] = double(ones[i][bit]) / n[i];
      if (!std::all_of(rest_steps.begin(), rest_steps.end(), [&](int i) { return flips[i][bit] == 0; })) continue;

      for (bool set_when_doing : {true, false}) {
        const double score = switch_score(bit, set_when_doing);
        if (score > 0.6) {
          found.push_back({.id = id,
                           .kind = Candidate::Switch,
                           .start = bit,
                           .size = 1,
                           .score = std::round(score * 1000) / 1000,
                           .evidence = set_when_doing
                                           ? QObject::tr("set in every \"do\" step, clear in every \"rest\" step")
                                           : QObject::tr("clear in every \"do\" step, set in every \"rest\" step")});
        }
      }
      if (blinks(bit)) {
        int min_flips = std::numeric_limits<int>::max();
        QStringList counts;
        for (int i : do_steps) {
          min_flips = std::min(min_flips, flips[i][bit]);
          counts << QString::number(flips[i][bit]);
        }
        found.push_back(
            {.id = id,
             .kind = Candidate::Blink,
             .start = bit,
             .size = 1,
             .score = std::round(std::min(1.0, min_flips / 6.0) * 1000) / 1000,
             .evidence = QObject::tr("toggles %1 times in the \"do\" steps, never at rest").arg(counts.join(", "))});
      }
    }
  }

  std::sort(found.begin(), found.end(), [](const Candidate& a, const Candidate& b) {
    return std::tie(b.score, a.id, a.start) < std::tie(a.score, b.id, b.start);
  });
  if (found.size() > kMaxCandidates) found.resize(kMaxCandidates);
  for (auto& c : found) {  // a picture of each: its value over the whole capture
    const auto& rows = series[c.id].second;
    const size_t stride = std::max<size_t>(1, rows.size() / 240);
    for (size_t k = 0; k < rows.size(); k += stride) {
      c.trace.emplace_back(rows[k].t - t_first, double(field(rows[k].data, c.start, c.size, c.is_signed)));
    }
  }
  res.candidates = std::move(found);
  return res;
}

}  // namespace guided
