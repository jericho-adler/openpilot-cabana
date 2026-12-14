#pragma once

#include "live_stream.h"

// A pretend car on bus 0, for trying Find a Signal and Guided Capture without hardware
// (cabana --pretend-car). Its driver follows those tools: the car holds still while a
// baseline is recorded, changes are watched for or a guided capture runs; the brake goes down two seconds after
// watching starts (two seconds down, three up, for as long as the watching lasts), and
// during a guided capture the brake is pressed in every "do" step, whatever the item.
class PretendCarStream : public LiveStream {
  Q_OBJECT

 public:
  PretendCarStream(QObject* parent) : LiveStream(parent) {}
  ~PretendCarStream() { stop(); }
  QString routeName() const override { return tr("Pretend car"); }

 protected:
  void streamThread() override;
};
