#include "tools/guided_capture.h"

#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QShortcut>
#include <QStackedWidget>
#include <QTextStream>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <cmath>

#include "core/commands/commands.h"
#include "modules/settings/settings.h"
#include "modules/system/stream_manager.h"

namespace {

// What a guided capture file holds and what to do with it, for whoever decodes it: a person or an AI agent.
const char* kFormat =
    "candump -l format, one line per CAN frame: (time) canN ID#DATA. time is seconds on the same clock as the "
    "step times. canN is bus N. ID is hexadecimal; DATA is the payload in hex, first byte first. Frames longer "
    "than 8 bytes are written with a single '#', which is how Cabana reads them back.";
const char* kTask =
    "Find the bits that follow the steps. \"do\" steps are when the action was happening, \"rest\" steps when it "
    "was not. A switch is one bit that is set during every \"do\" step and clear during every \"rest\" step; a "
    "value (pedal, angle) moves smoothly during \"do\" steps. known_signals lists what is already mapped, with "
    "start bits and byte order as in a DBC file.";

QString slug(const QString& text) {
  QString out;
  for (QChar ch : text.toLower()) out += ch.isLetterOrNumber() ? ch : QChar('_');
  while (out.contains("__")) out.replace("__", "_");
  out = out.mid(out.startsWith('_') ? 1 : 0);
  if (out.endsWith('_')) out.chop(1);
  return out.isEmpty() ? QStringLiteral("item") : out;
}

QString hexAddress(uint32_t address) { return "0x" + QString::number(address, 16).toUpper(); }

// A small picture of a candidate across the whole capture, with the "do" steps shaded.
class TraceView : public QWidget {
 public:
  TraceView(const guided::Candidate& c, const std::vector<std::tuple<double, double, bool>>& steps, QWidget* parent)
      : QWidget(parent), trace_(c.trace), steps_(steps) {
    setMinimumSize(220, 44);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
  }

 protected:
  void paintEvent(QPaintEvent*) override {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const QRectF r = QRectF(rect()).adjusted(1, 3, -1, -3);
    p.fillRect(rect(), palette().color(QPalette::Base));
    if (trace_.empty()) return;
    const double t1 = std::max(trace_.back().first, steps_.empty() ? 0.0 : std::get<1>(steps_.back()));
    auto x = [&](double t) { return r.left() + r.width() * t / std::max(t1, 1e-6); };
    QColor shade = palette().color(QPalette::Highlight);
    shade.setAlpha(45);
    for (const auto& [a, z, is_do] : steps_) {
      if (is_do) p.fillRect(QRectF(x(a), r.top(), x(z) - x(a), r.height()), shade);
    }
    double lo = trace_.front().second, hi = lo;
    for (const auto& [t, v] : trace_) lo = std::min(lo, v), hi = std::max(hi, v);
    auto y = [&](double v) { return hi == lo ? r.center().y() : r.bottom() - r.height() * (v - lo) / (hi - lo); };
    QPainterPath path(QPointF(x(trace_.front().first), y(trace_.front().second)));
    for (const auto& [t, v] : trace_) path.lineTo(x(t), y(v));
    p.setPen(QPen(palette().color(QPalette::Highlight), 1.5));
    p.drawPath(path);
  }

 private:
  std::vector<std::pair<double, double>> trace_;
  std::vector<std::tuple<double, double, bool>> steps_;
};

}  // namespace

GuidedCaptureDlg::GuidedCaptureDlg(QWidget* parent) : QDialog(parent) {
  setWindowTitle(tr("Guided Capture"));
  setAttribute(Qt::WA_DeleteOnClose);
  resize(820, 620);

  pages_ = new QStackedWidget(this);
  pages_->addWidget(createItemsPage());
  pages_->addWidget(createRunnerPage());
  pages_->addWidget(createResultsPage());
  auto* layout = new QVBoxLayout(this);
  layout->addWidget(pages_);

  refresh_timer_ = new QTimer(this);
  connect(refresh_timer_, &QTimer::timeout, this, &GuidedCaptureDlg::refreshItems);
  refresh_timer_->start(500);
  step_timer_ = new QTimer(this);
  step_timer_->setInterval(100);
  connect(step_timer_, &QTimer::timeout, this, &GuidedCaptureDlg::tick);
  connect(&StreamManager::instance(), &StreamManager::streamChanged, this, [this]() {
    stopCapture();
    captures_.clear();
    pages_->setCurrentIndex(0);
    refreshItems();
  });

  loadItems();
}

GuidedCaptureDlg::~GuidedCaptureDlg() {
  if (running_ >= 0) StreamManager::stream()->setGuidedAction(0);
}

QWidget* GuidedCaptureDlg::createItemsPage() {
  QWidget* page = new QWidget(this);
  auto* layout = new QVBoxLayout(page);
  layout->setContentsMargins(0, 0, 0, 0);

  auto* intro = new QLabel(
      tr("Pick something that is not mapped yet and press <b>Record</b>. Cabana tells you what to do, one step at a "
         "time, and saves the frames with the time of every step. <b>Find signal</b> then lists what followed your "
         "steps, and <b>Save</b> adds it to the DBC under the item's name. Needs a live source (panda, SocketCAN, "
         "a comma device, or <code>--pretend-car</code>)."),
      page);
  intro->setWordWrap(true);
  layout->addWidget(intro);

  tree_ = new QTreeWidget(page);
  tree_->setColumnCount(3);
  tree_->setHeaderLabels({tr("Item"), tr("Status"), tr("Before you start")});
  tree_->setRootIsDecorated(false);
  tree_->setAlternatingRowColors(true);
  tree_->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
  tree_->header()->setSectionResizeMode(1, QHeaderView::Interactive);
  tree_->header()->resizeSection(1, 260);
  tree_->header()->setStretchLastSection(true);
  layout->addWidget(tree_, 1);

  auto* buttons = new QHBoxLayout();
  record_btn_ = new QPushButton(tr("Record"), page);
  record_btn_->setDefault(true);
  find_btn_ = new QPushButton(tr("Find signal"), page);
  auto* add_btn = new QPushButton(tr("Add custom..."), page);
  remove_btn_ = new QPushButton(tr("Remove"), page);
  beep_ = new QCheckBox(tr("Beep at each step"), page);
  beep_->setChecked(true);
  buttons->addWidget(record_btn_);
  buttons->addWidget(find_btn_);
  buttons->addStretch(1);
  buttons->addWidget(beep_);
  buttons->addWidget(add_btn);
  buttons->addWidget(remove_btn_);
  layout->addLayout(buttons);

  folder_label_ = new QLabel(page);
  folder_label_->setForegroundRole(QPalette::PlaceholderText);
  folder_label_->setTextInteractionFlags(Qt::TextSelectableByMouse);
  folder_label_->setText(tr("Recordings are saved in %1").arg(QDir(settings.log_path).filePath("guided")));
  layout->addWidget(folder_label_);

  connect(tree_, &QTreeWidget::currentItemChanged, this, &GuidedCaptureDlg::updateButtons);
  connect(tree_, &QTreeWidget::itemDoubleClicked, this, [this]() {
    if (find_btn_->isEnabled()) find_btn_->click();
  });
  connect(record_btn_, &QPushButton::clicked, this, &GuidedCaptureDlg::startCapture);
  connect(find_btn_, &QPushButton::clicked, this, [this]() {
    if (auto* item = selectedItem()) showResults(item->id);
  });
  connect(add_btn, &QPushButton::clicked, this, &GuidedCaptureDlg::addCustom);
  connect(remove_btn_, &QPushButton::clicked, this, &GuidedCaptureDlg::removeCustom);
  return page;
}

QWidget* GuidedCaptureDlg::createRunnerPage() {
  QWidget* page = new QWidget(this);
  auto* layout = new QVBoxLayout(page);
  run_item_ = new QLabel(page);
  run_item_->setWordWrap(true);
  run_step_ = new QLabel(page);
  run_step_->setForegroundRole(QPalette::PlaceholderText);
  run_text_ = new QLabel(page);
  run_text_->setWordWrap(true);
  run_text_->setAlignment(Qt::AlignCenter);
  QFont big = run_text_->font();
  big.setPointSizeF(big.pointSizeF() * 2.2);
  big.setBold(true);
  run_text_->setFont(big);
  run_count_ = new QLabel(page);
  run_count_->setAlignment(Qt::AlignCenter);
  QFont huge = run_count_->font();
  huge.setPointSizeF(huge.pointSizeF() * 4);
  run_count_->setFont(huge);
  run_bar_ = new QProgressBar(page);
  run_bar_->setTextVisible(false);
  run_bar_->setRange(0, 1000);

  next_btn_ = new QPushButton(tr("Next (Space)"), page);
  auto* cancel_btn = new QPushButton(tr("Cancel"), page);
  cancel_btn->setToolTip(tr("Stop here. Nothing is saved."));
  auto* buttons = new QHBoxLayout();
  buttons->addStretch(1);
  buttons->addWidget(next_btn_);
  buttons->addWidget(cancel_btn);

  layout->addWidget(run_item_);
  layout->addWidget(run_step_);
  layout->addStretch(1);
  layout->addWidget(run_text_);
  layout->addWidget(run_count_);
  layout->addStretch(1);
  layout->addWidget(run_bar_);
  layout->addLayout(buttons);

  auto* space = new QShortcut(QKeySequence(Qt::Key_Space), page);
  connect(space, &QShortcut::activated, this, [this]() {
    if (pages_->currentIndex() == 1 && next_btn_->isVisible()) nextStep();
  });
  connect(next_btn_, &QPushButton::clicked, this, &GuidedCaptureDlg::nextStep);
  connect(cancel_btn, &QPushButton::clicked, this, [this]() {
    stopCapture();
    pages_->setCurrentIndex(0);
  });
  return page;
}

QWidget* GuidedCaptureDlg::createResultsPage() {
  QWidget* page = new QWidget(this);
  auto* layout = new QVBoxLayout(page);
  layout->setContentsMargins(0, 0, 0, 0);
  res_title_ = new QLabel(page);
  QFont f = res_title_->font();
  f.setPointSizeF(f.pointSizeF() * 1.3);
  f.setBold(true);
  res_title_->setFont(f);
  res_summary_ = new QLabel(page);
  res_summary_->setWordWrap(true);
  res_summary_->setTextInteractionFlags(Qt::TextSelectableByMouse);

  auto* scroll = new QScrollArea(page);
  scroll->setWidgetResizable(true);
  scroll->setFrameShape(QFrame::NoFrame);
  auto* list = new QWidget(scroll);
  res_list_ = new QVBoxLayout(list);
  res_list_->setContentsMargins(0, 0, 0, 0);
  scroll->setWidget(list);

  auto* back = new QPushButton(tr("Back"), page);
  auto* buttons = new QHBoxLayout();
  buttons->addStretch(1);
  buttons->addWidget(back);

  layout->addWidget(res_title_);
  layout->addWidget(res_summary_);
  layout->addWidget(scroll, 1);
  layout->addLayout(buttons);
  connect(back, &QPushButton::clicked, this, [this]() {
    pages_->setCurrentIndex(0);
    refreshItems();
  });
  return page;
}

void GuidedCaptureDlg::loadItems() {
  auto timed = [](const QString& do_text, const QString& undo_text, double hold = 4, double rest = 4, int reps = 3) {
    std::vector<StepDef> steps = {{tr("Don't touch anything."), 5, false}};
    for (int i = 0; i < reps; ++i) {
      steps.push_back({do_text, hold, true});
      steps.push_back({undo_text, rest, false});
    }
    return steps;
  };
  auto button = [&](const QString& where, const QString& what) {
    return timed(tr("Press and hold the %1 steering-wheel button (%2).").arg(where, what), tr("Let go."), 3);
  };
  auto blind_spot = [](const QString& side) {
    std::vector<StepDef> steps = {
        {tr("Drive normally with no car beside you on the %1. Keep going until the countdown ends.").arg(side), 20,
         false}};
    for (int i = 0; i < 2; ++i) {
      steps.push_back({tr("When the %1 mirror light comes ON, press Next.").arg(side.toUpper()), 0, false});
      steps.push_back({tr("When it goes OFF, press Next."), 0, true});
    }
    return steps;
  };
  const QString drive_two = tr("Needs a drive on a multi-lane road, with someone else at the laptop.");

  std::vector<StepDef> steering = {{tr("Hands off the wheel. Don't touch anything."), 5, false}};
  for (const QString& side : {tr("LEFT"), tr("RIGHT"), tr("LEFT")}) {
    steering.push_back({tr("Turn the wheel slowly a quarter turn %1 and hold it there.").arg(side), 5, true});
    steering.push_back({tr("Turn it back to straight ahead and let go."), 5, false});
  }
  auto brake = timed(tr("Press the brake firmly and hold it."), tr("Release the brake."));
  brake.push_back({tr("Press the brake slowly, from light to firm."), 4, true});
  brake.push_back({tr("Release it slowly."), 4, false});
  std::vector<StepDef> regen = {{tr("Drive at a steady speed, foot on the accelerator."), 8, false}};
  for (int i = 0; i < 3; ++i) {
    regen.push_back({tr("Lift your foot off the accelerator and let the car slow down by itself."), 5, true});
    regen.push_back({tr("Accelerate gently back to a steady speed."), 8, false});
  }

  items_ = {
      {"steering", tr("Steering angle"), {"steering_angle"}, tr("Car parked, wheels on the ground."), steering},
      {"left_blinker",
       tr("Left blinker"),
       {"turn_lamp_left"},
       "",
       timed(tr("Push the stalk to signal LEFT and leave it on."), tr("Cancel the indicator."), 6)},
      {"right_blinker",
       tr("Right blinker"),
       {"turn_lamp_right"},
       "",
       timed(tr("Push the stalk to signal RIGHT and leave it on."), tr("Cancel the indicator."), 6)},
      {"brake", tr("Brake"), {"brake_pressed", "brake_pedal"}, "", brake},
      {"accelerator",
       tr("Accelerator"),
       {"accel_pedal"},
       tr("Car in P."),
       timed(tr("Press the accelerator slowly to the floor and hold it."), tr("Release it slowly."), 5, 5, 2)},
      {"blind_spot_left", tr("Left blind spot"), {"blind_spot_left"}, drive_two, blind_spot(tr("left"))},
      {"blind_spot_right", tr("Right blind spot"), {"blind_spot_right"}, drive_two, blind_spot(tr("right"))},
      {"regen",
       tr("Regenerative braking"),
       {"regen"},
       tr("Needs a drive: someone else at the laptop, a straight road with no traffic behind."),
       regen},
      {"btn_left", tr("Left steering-wheel button"), {"btn_left"}, "", button(tr("LEFT"), "←")},
      {"btn_right", tr("Right steering-wheel button"), {"btn_right"}, "", button(tr("RIGHT"), "→")},
      {"btn_top", tr("Top steering-wheel button"), {"btn_top"}, "", button(tr("TOP"), tr("resume / +"))},
      {"btn_bottom", tr("Bottom steering-wheel button"), {"btn_bottom"}, "", button(tr("BOTTOM"), "−")},
      {"btn_center", tr("Centre steering-wheel button"), {"btn_center"}, "", button(tr("CENTRE"), tr("set / standby"))},
      {"radar_closer",
       tr("Following distance: closer"),
       {"radar_closer"},
       "",
       button(tr("shorter-gap"), tr("closer to the car in front"))},
      {"radar_further",
       tr("Following distance: further"),
       {"radar_further"},
       "",
       button(tr("longer-gap"), tr("further from the car in front"))},
  };

  const QJsonArray custom = QJsonDocument::fromJson(settings.guided_custom_items).array();
  for (const auto& v : custom) {
    const QJsonObject o = v.toObject();
    const QString name = o["name"].toString(), do_text = o["do"].toString(), undo_text = o["undo"].toString();
    if (name.isEmpty() || do_text.isEmpty()) continue;
    items_.push_back(
        {"custom_" + slug(name), name, {slug(name)}, "", timed(do_text, undo_text), true, do_text, undo_text});
  }

  tree_->clear();
  for (const auto& item : items_) {
    auto* row = new QTreeWidgetItem(tree_, {item.name, "", item.before});
    row->setToolTip(2, item.before);
  }
  tree_->setCurrentItem(tree_->topLevelItem(0));
  refreshItems();
}

void GuidedCaptureDlg::refreshItems() {
  if (pages_->currentIndex() != 0) return;
  auto* stream = StreamManager::stream();
  auto* dbc = GetDBC();
  for (int i = 0; i < (int)items_.size() && i < tree_->topLevelItemCount(); ++i) {
    const auto& item = items_[i];
    QString status;
    // Mapped: a signal with one of the item's names exists. Show its live value.
    for (const auto& [id, snap] : stream->snapshots()) {
      const auto* msg = dbc->msg(id);
      if (!msg) continue;
      for (const auto& name : item.signal_names) {
        if (const auto* sig = msg->sig(name)) {
          auto v = sig->parse(snap->data.data(), snap->size);
          status = tr("Mapped · %1.%2 = %3").arg(msg->name, name, v ? sig->formatValue(*v) : "—");
          break;
        }
      }
      if (!status.isEmpty()) break;
    }
    if (status.isEmpty()) {
      for (const auto& name : item.signal_names) {
        if (dbc->signalNames().contains(name)) status = tr("Mapped · %1").arg(name);
      }
    }
    if (status.isEmpty() && captures_.contains(item.id)) {
      status = tr("Recorded · %1 frames").arg(captures_[item.id].frames);
    }
    if (status.isEmpty()) status = tr("Not mapped");
    auto* row = tree_->topLevelItem(i);
    if (row->text(1) != status) row->setText(1, status);
  }
  updateButtons();
}

void GuidedCaptureDlg::updateButtons() {
  const Item* item = selectedItem();
  record_btn_->setEnabled(item != nullptr);
  record_btn_->setText(item && captures_.contains(item->id) ? tr("Record again") : tr("Record"));
  find_btn_->setEnabled(item && captures_.contains(item->id));
  remove_btn_->setEnabled(item && item->custom);
}

const GuidedCaptureDlg::Item* GuidedCaptureDlg::selectedItem() const {
  const int i = tree_->indexOfTopLevelItem(tree_->currentItem());
  return i >= 0 && i < (int)items_.size() ? &items_[i] : nullptr;
}

void GuidedCaptureDlg::startCapture() {
  const Item* item = selectedItem();
  if (!item) return;
  auto* stream = StreamManager::stream();
  if (!StreamManager::instance().hasStream() || !stream->liveStreaming()) {
    QMessageBox::information(this, tr("Guided Capture"),
                             tr("Guided capture records what happens on the bus while you do something, so it needs a "
                                "live source: a panda, SocketCAN, a comma device, or <code>cabana --pretend-car</code> "
                                "to try it."));
    return;
  }
  if (stream->isPaused()) stream->pause(false);
  if (stream->snapshots().empty() &&
      QMessageBox::question(this, tr("Guided Capture"),
                            tr("Nothing has arrived from the bus yet, so nothing would be "
                               "recorded. Record anyway?")) != QMessageBox::Yes) {
    return;
  }

  running_ = item - items_.data();
  rec_steps_.clear();
  run_item_->setText(item->before.isEmpty() ? QStringLiteral("<b>%1</b>").arg(item->name)
                                            : QStringLiteral("<b>%1</b> · %2").arg(item->name, item->before));
  pages_->setCurrentIndex(1);
  clock_.start();
  step_timer_->start();
  beginStep(0);
}

void GuidedCaptureDlg::beginStep(int index) {
  const auto& item = items_[running_];
  const auto& st = item.steps[index];
  auto* stream = StreamManager::stream();
  const double now = stream->currentSec();
  if (!rec_steps_.empty()) rec_steps_.back().end = now;
  rec_steps_.push_back({now, now, st.is_do});
  stream->setGuidedAction(st.is_do ? 2 : 1);

  step_ = index;
  step_secs_ = st.secs;
  step_until_ = st.secs > 0 ? clock_.elapsed() / 1000.0 + st.secs : 0;
  run_step_->setText(tr("Step %1 of %2").arg(index + 1).arg(item.steps.size()));
  run_text_->setText(st.text);
  next_btn_->setVisible(st.secs <= 0);
  run_count_->setText(st.secs > 0 ? QString::number(std::ceil(st.secs)) : "");
  run_bar_->setValue(0);
  if (beep_->isChecked()) QApplication::beep();
}

void GuidedCaptureDlg::tick() {
  if (running_ < 0 || step_until_ <= 0) return;
  const double left = step_until_ - clock_.elapsed() / 1000.0;
  if (left <= 0) {
    nextStep();
    return;
  }
  run_count_->setText(QString::number(std::ceil(left)));
  run_bar_->setValue(std::lround(1000 * (1 - left / step_secs_)));
}

void GuidedCaptureDlg::nextStep() {
  if (running_ < 0) return;
  if (step_ + 1 < (int)items_[running_].steps.size()) {
    beginStep(step_ + 1);
  } else {
    finishCapture();
  }
}

void GuidedCaptureDlg::finishCapture() {
  const Item item = items_[running_];
  rec_steps_.back().end = StreamManager::stream()->currentSec();
  Capture cap;
  cap.steps = rec_steps_;
  stopCapture();
  if (beep_->isChecked()) QApplication::beep();

  const QString error = saveCapture(item, cap);
  captures_[item.id] = cap;
  showResults(item.id);
  if (!error.isEmpty()) res_summary_->setText(res_summary_->text() + "<br/><b>" + error.toHtmlEscaped() + "</b>");
}

void GuidedCaptureDlg::stopCapture() {
  step_timer_->stop();
  if (running_ >= 0) StreamManager::stream()->setGuidedAction(0);
  running_ = -1;
  step_ = -1;
}

QString GuidedCaptureDlg::saveCapture(const Item& item, Capture& cap) {
  auto* stream = StreamManager::stream();
  const double t0 = cap.steps.front().start, t1 = cap.steps.back().end;
  QDir dir(QDir(settings.log_path).filePath("guided"));
  if (!dir.mkpath(".")) return tr("Could not create %1").arg(dir.path());
  const QString base = item.id + "-" + QDateTime::currentDateTime().toString("yyyyMMdd-hhmmss");
  cap.log_file = dir.filePath(base + ".log");
  cap.json_file = dir.filePath(base + ".json");

  QFile log(cap.log_file);
  if (!log.open(QIODevice::WriteOnly | QIODevice::Text)) return tr("Could not write %1").arg(cap.log_file);
  QTextStream out(&log);
  const auto& events = stream->allEvents();
  auto it = std::ranges::lower_bound(events, stream->toMonoNs(t0), {}, &CanEvent::mono_ns);
  for (; it != events.end() && (*it)->mono_ns <= stream->toMonoNs(t1); ++it) {
    const CanEvent* e = *it;
    out << QString::asprintf("(%.6f) can%d %0*X#", stream->toSeconds(e->mono_ns), e->src, e->address > 0x7FF ? 8 : 3,
                             e->address)
        << QByteArray::fromRawData((const char*)e->dat, e->size).toHex().toUpper() << '\n';
    cap.frames++;
  }
  log.close();

  QJsonArray steps;
  for (size_t i = 0; i < cap.steps.size(); ++i) {
    const auto& st = cap.steps[i];
    steps.append(QJsonObject{{"n", int(i + 1)},
                             {"kind", st.is_do ? "do" : "rest"},
                             {"instruction", item.steps[i].text},
                             {"start", st.start},
                             {"end", st.end},
                             {"start_s", std::round((st.start - t0) * 100) / 100},
                             {"end_s", std::round((st.end - t0) * 100) / 100}});
  }
  QJsonObject known;
  for (const auto& [address, msg] : GetDBC()->getMessages()) {
    for (const auto* sig : msg.getSignals()) {
      known[sig->name] = QJsonObject{{"message", msg.name},
                                     {"address", hexAddress(address)},
                                     {"start_bit", sig->start_bit},
                                     {"size", sig->size},
                                     {"byte_order", sig->is_little_endian ? "little_endian" : "big_endian"},
                                     {"signed", sig->is_signed},
                                     {"factor", sig->factor},
                                     {"offset", sig->offset},
                                     {"unit", sig->unit}};
    }
  }
  QJsonObject meta{{"item", item.id},
                   {"name", item.name},
                   {"wanted_signals", QJsonArray::fromStringList(item.signal_names)},
                   {"recorded", QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss")},
                   {"file", QFileInfo(cap.log_file).fileName()},
                   {"frames", cap.frames},
                   {"source", stream->routeName()},
                   {"format", kFormat},
                   {"task", kTask},
                   {"capture_start", t0},
                   {"steps", steps},
                   {"known_signals", known}};
  if (!item.before.isEmpty()) meta["conditions"] = item.before;
  QFile json(cap.json_file);
  if (!json.open(QIODevice::WriteOnly)) return tr("Could not write %1").arg(cap.json_file);
  json.write(QJsonDocument(meta).toJson());
  return {};
}

void GuidedCaptureDlg::showResults(const QString& item_id) {
  auto it = std::ranges::find(items_, item_id, &Item::id);
  if (it == items_.end() || !captures_.contains(item_id)) return;
  const Item& item = *it;
  const Capture& cap = captures_[item_id];

  QApplication::setOverrideCursor(Qt::WaitCursor);
  const guided::Result res = guided::analyse(StreamManager::stream(), cap.steps);
  QApplication::restoreOverrideCursor();

  while (auto* child = res_list_->takeAt(0)) {
    delete child->widget();
    delete child;
  }
  res_title_->setText(tr("Find signal: %1").arg(item.name));
  const QString files = tr("Saved as <code>%1</code> (%2 frames) and <code>%3</code>.")
                            .arg(QFileInfo(cap.log_file).fileName())
                            .arg(cap.frames)
                            .arg(QFileInfo(cap.json_file).fileName());
  if (!res.error.isEmpty()) {
    res_summary_->setText(res.error + " " + files);
  } else if (res.candidates.empty()) {
    res_summary_->setText(
        tr("<b>Nothing in this recording follows the steps.</b> The item is probably not on this bus, "
           "or the steps were not followed closely. %1 Those two files are everything someone else "
           "needs to look at it.")
            .arg(files));
  } else {
    res_summary_->setText(tr("What followed your steps, best match first. The picture shows each one across the "
                             "recording, with the \"do\" steps shaded. <b>Save</b> adds it to the DBC. %1")
                              .arg(files));
  }

  static const QStringList kinds = {tr("on/off"), tr("blinking"), tr("value")};
  static const char* kSuffix[] = {"switch", "blink", "value"};
  for (size_t k = 0; k < res.candidates.size(); ++k) {
    const auto& c = res.candidates[k];
    auto* row = new QFrame();
    row->setFrameShape(QFrame::StyledPanel);
    auto* grid = new QGridLayout(row);

    auto* score = new QProgressBar(row);
    score->setRange(0, 100);
    score->setValue(std::lround(c.score * 100));
    score->setTextVisible(false);
    score->setFixedSize(60, 8);
    score->setToolTip(tr("Score %1").arg(c.score, 0, 'f', 2));
    const auto* msg = GetDBC()->msg(c.id);
    auto* what = new QLabel(QStringLiteral("<b>%1</b>%2 · bus %3 · %4 · <i>%5</i>")
                                .arg(hexAddress(c.id.address), msg ? " " + msg->name.toHtmlEscaped() : QString())
                                .arg(c.id.source)
                                .arg(c.bitsText(), kinds[c.kind]),
                            row);
    auto* evidence = new QLabel(c.evidence, row);
    evidence->setForegroundRole(QPalette::PlaceholderText);
    auto* name = new QLineEdit(row);
    const auto& first = res.candidates.front();
    name->setText(item.signal_names.value(0) +
                  (k && c.kind != first.kind ? QString("_") + kSuffix[c.kind] : QString()));
    name->setMaximumWidth(200);
    auto* save = new QPushButton(tr("Save"), row);
    auto* show = new QPushButton(tr("Show"), row);
    show->setToolTip(tr("Open this message in the main window"));

    grid->addWidget(score, 0, 0);
    grid->addWidget(what, 0, 1);
    grid->addWidget(name, 0, 2);
    grid->addWidget(save, 0, 3);
    grid->addWidget(show, 0, 4);
    grid->addWidget(evidence, 1, 1, 1, 4);
    grid->addWidget(new TraceView(c, res.steps, row), 2, 1, 1, 4);
    grid->setColumnStretch(1, 1);
    res_list_->addWidget(row);

    connect(show, &QPushButton::clicked, this, [this, id = c.id]() { emit openMessage(id); });
    connect(save, &QPushButton::clicked, this, [this, c, name, save]() {
      const QString sig_name = name->text().trimmed();
      if (sig_name.isEmpty()) return;
      if (const auto* m = GetDBC()->msg(c.id); m && m->sig(sig_name)) {
        QMessageBox::warning(this, tr("Guided Capture"),
                             tr("%1 already has a signal called %2.").arg(m->name, sig_name));
        return;
      }
      UndoStack::push(new AddSigCommand(c.id, c.toSignal(sig_name)));
      save->setEnabled(false);
      save->setText(tr("Saved"));
      emit openMessage(c.id);
    });
  }
  res_list_->addStretch(1);
  pages_->setCurrentIndex(2);
}

void GuidedCaptureDlg::addCustom() {
  QDialog dlg(this);
  dlg.setWindowTitle(tr("Add custom item"));
  auto* form = new QFormLayout(&dlg);
  auto* name = new QLineEdit(&dlg);
  auto* do_text = new QLineEdit(&dlg);
  auto* undo_text = new QLineEdit(&dlg);
  name->setPlaceholderText(tr("Hazard lights"));
  do_text->setPlaceholderText(tr("Press the hazard button."));
  undo_text->setPlaceholderText(tr("Press it again to switch them off."));
  form->addRow(tr("Name"), name);
  form->addRow(tr("What to do"), do_text);
  form->addRow(tr("How to undo it"), undo_text);
  auto* box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
  form->addRow(box);
  connect(box, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
  connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
  if (dlg.exec() != QDialog::Accepted) return;

  const QString n = name->text().trimmed().left(120), d = do_text->text().trimmed().left(120);
  if (n.isEmpty() || d.isEmpty()) {
    QMessageBox::warning(this, tr("Guided Capture"), tr("A name and what to do are needed."));
    return;
  }
  if (std::ranges::any_of(items_, [&](const Item& i) { return i.id == "custom_" + slug(n); })) {
    QMessageBox::warning(this, tr("Guided Capture"), tr("There is already an item with that name."));
    return;
  }
  const QString u = undo_text->text().trimmed().left(120);
  const QString undo = u.isEmpty() ? tr("Stop and let go.") : u;
  StepDef rest0{tr("Don't touch anything."), 5, false};
  std::vector<StepDef> steps = {rest0};
  for (int i = 0; i < 3; ++i) {
    steps.push_back({d, 4, true});
    steps.push_back({undo, 4, false});
  }
  items_.push_back({"custom_" + slug(n), n, {slug(n)}, "", steps, true, d, undo});
  new QTreeWidgetItem(tree_, {n, "", ""});
  tree_->setCurrentItem(tree_->topLevelItem(tree_->topLevelItemCount() - 1));
  saveCustomItems();
  refreshItems();
}

void GuidedCaptureDlg::removeCustom() {
  const int i = tree_->indexOfTopLevelItem(tree_->currentItem());
  if (i < 0 || i >= (int)items_.size() || !items_[i].custom) return;
  items_.erase(items_.begin() + i);
  delete tree_->takeTopLevelItem(i);
  saveCustomItems();
  refreshItems();
}

void GuidedCaptureDlg::saveCustomItems() {
  QJsonArray custom;
  for (const auto& item : items_) {
    if (item.custom) custom.append(QJsonObject{{"name", item.name}, {"do", item.do_text}, {"undo", item.undo_text}});
  }
  settings.guided_custom_items = QJsonDocument(custom).toJson(QJsonDocument::Compact);
}

void GuidedCaptureDlg::closeEvent(QCloseEvent* event) {
  if (running_ >= 0 &&
      QMessageBox::question(this, tr("Guided Capture"), tr("A capture is running. Stop it? Nothing is saved.")) !=
          QMessageBox::Yes) {
    event->ignore();
    return;
  }
  stopCapture();
  QDialog::closeEvent(event);
}
