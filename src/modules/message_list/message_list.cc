#include "message_list.h"

#include <QCheckBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QScrollBar>
#include <QTimer>
#include <QVBoxLayout>

#include "common.h"
#include "common/timing.h"
#include "core/commands/commands.h"
#include "modules/settings/settings.h"
#include "modules/system/stream_manager.h"
#include "widgets/tool_button.h"

MessageList::MessageList(QWidget* parent) : QWidget(parent) {
  QVBoxLayout* main_layout = new QVBoxLayout(this);
  main_layout->setContentsMargins(0, 0, 0, 0);

  table_ = new MessageTable(this);
  model_ = new MessageModel(this);
  header_ = new MessageHeader(this);
  delegate_ = new MessageDelegate(table_, CallerType::MessageList);
  menu_ = new QMenu(this);

  table_->setItemDelegate(delegate_);
  table_->setModel(model_);  // Set model before configuring header sections
  table_->setHeader(header_);

  header_->blockSignals(true);
  header_->setSectionsMovable(true);
  header_->setContextMenuPolicy(Qt::CustomContextMenu);
  header_->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
  header_->setStretchLastSection(true);

  header_->blockSignals(false);
  header_->setSortIndicator(MessageModel::Column::NAME, Qt::AscendingOrder);

  const bool restored = restoreHeaderState(settings.message_header_state);
  // The New column came after the saved layouts: show it, narrow, right after ID so it is in view.
  if (!restored || settings.message_header_state.isEmpty() ||
      header_->visualIndex(MessageModel::Column::NEW) == header_->count() - 1) {
    header_->moveSection(header_->visualIndex(MessageModel::Column::NEW),
                         header_->visualIndex(MessageModel::Column::ADDRESS) + 1);
    header_->resizeSection(MessageModel::Column::NEW, 48);
  }

  main_layout->addWidget(createToolBar());
  main_layout->addWidget(createHuntBar());
  main_layout->addWidget(table_);

  setWhatsThis(tr(R"(
    <b>Message View</b><br/>
    <span style="color:gray">Byte color</span><br />
    <span style="color:gray;">■ </span> constant changing<br />
    <span style="color:blue;">■ </span> increasing<br />
    <span style="color:red;">■ </span> decreasing<br />
    <span style="color:gray">Shortcuts</span><br />
    Horizontal Scrolling: <span style="background-color:lightGray;color:gray">&nbsp;shift+wheel&nbsp;</span>
  )"));

  setupConnections();
}

QWidget* MessageList::createToolBar() {
  QWidget* toolbar = new QWidget(this);
  QHBoxLayout* layout = new QHBoxLayout(toolbar);
  layout->setContentsMargins(0, 4, 0, 0);
  layout->setSpacing(style()->pixelMetric(QStyle::PM_ToolBarItemSpacing));

  layout->addWidget(mute_active_btn_ = new ToolButton("ban"));
  mute_active_btn_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
  mute_active_btn_->setText(tr("Mute Active"));
  mute_active_btn_->setToolTip(
      tr("Mute Active Bits\n"
         "Silences currently changing bits to isolate new transitions."));
  layout->addWidget(unmute_all_btn_ = new ToolButton("refresh-ccw"));
  unmute_all_btn_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
  unmute_all_btn_->setText(tr("Unmute All"));
  unmute_all_btn_->setToolTip(
      tr("Unmute All Bits\n"
         "Restores highlighting for all data bits."));

  suppress_defined_signals_ = new QCheckBox(tr("Mute Defined"), this);
  suppress_defined_signals_->setFocusPolicy(Qt::NoFocus);
  suppress_defined_signals_->setToolTip(
      tr("Mute Defined Signals\n"
         "Silences bits already assigned to DBC signals to focus on unknown data."));
  layout->addWidget(suppress_defined_signals_);

  layout->addStretch(1);
  auto view_button = new ToolButton("ellipsis", tr("View..."));
  view_button->setMenu(menu_);
  view_button->setPopupMode(QToolButton::InstantPopup);
  view_button->setStyleSheet("QToolButton::menu-indicator { image: none; }");
  layout->addWidget(view_button);

  connect(mute_active_btn_, &ToolButton::clicked, this, [this]() { suppressHighlighted(true); });
  connect(unmute_all_btn_, &ToolButton::clicked, this, [this]() { suppressHighlighted(false); });
  connect(suppress_defined_signals_, &QCheckBox::stateChanged, this,
          [this]() { StreamManager::stream()->suppressDefinedSignals(suppress_defined_signals_->isChecked()); });

  suppressHighlighted(false);
  return toolbar;
}

QWidget* MessageList::createHuntBar() {
  QWidget* bar = new QWidget(this);
  QVBoxLayout* rows = new QVBoxLayout(bar);
  rows->setContentsMargins(0, 2, 0, 0);
  rows->setSpacing(2);
  QHBoxLayout* layout = new QHBoxLayout();
  layout->setSpacing(style()->pixelMetric(QStyle::PM_ToolBarItemSpacing));
  rows->addLayout(layout);

  layout->addWidget(new QLabel(tr("<b>Find a signal:</b>"), bar));
  layout->addWidget(hunt_baseline_btn_ = new QPushButton(tr("1 \u00b7 Record baseline"), bar));
  hunt_baseline_btn_->setToolTip(
      tr("Record Baseline\n"
         "Keep the car still for a few seconds. Every bit that changes now\n"
         "changes on its own (counters, checksums, noise) and is left out later."));
  layout->addWidget(hunt_watch_btn_ = new QPushButton(tr("2 \u00b7 Watch for changes"), bar));
  hunt_watch_btn_->setToolTip(
      tr("Watch for Changes\n"
         "Then do one thing: press the brake, turn the wheel, flick a stalk.\n"
         "Bits that change now and did not change in the baseline are outlined,\n"
         "and their messages move to the top of the list with a count in the New column."));
  layout->addWidget(hunt_reset_btn_ = new QPushButton(tr("Reset"), bar));
  hunt_reset_btn_->setToolTip(tr("Forget the baseline and the new bits"));
  for (auto* b : {hunt_baseline_btn_, hunt_watch_btn_, hunt_reset_btn_}) {
    b->setFocusPolicy(Qt::NoFocus);
    b->setCheckable(b != hunt_reset_btn_);
  }

  layout->addStretch(1);

  hunt_hint_ = new QLabel(bar);
  hunt_hint_->setForegroundRole(QPalette::PlaceholderText);
  hunt_hint_->setWordWrap(true);
  rows->addWidget(hunt_hint_);

  hunt_timer_ = new QTimer(this);
  hunt_timer_->setInterval(500);
  connect(hunt_timer_, &QTimer::timeout, this, &MessageList::updateHuntBar);
  connect(hunt_baseline_btn_, &QPushButton::clicked, this,
          []() { StreamManager::stream()->startHunt(HuntPhase::Baseline); });
  connect(hunt_watch_btn_, &QPushButton::clicked, this, []() { StreamManager::stream()->startHunt(HuntPhase::Watch); });
  connect(hunt_reset_btn_, &QPushButton::clicked, this, []() { StreamManager::stream()->startHunt(HuntPhase::Idle); });
  updateHuntBar();
  return bar;
}

void MessageList::updateHuntBar() {
  auto* stream = StreamManager::stream();
  const HuntPhase phase = stream->huntPhase();
  const double secs = (nanos_since_boot() - stream->huntStartedNs()) / 1e9;
  hunt_baseline_btn_->setChecked(phase == HuntPhase::Baseline);
  hunt_watch_btn_->setChecked(phase == HuntPhase::Watch);
  hunt_reset_btn_->setEnabled(phase != HuntPhase::Idle);
  switch (phase) {
    case HuntPhase::Baseline:
      hunt_hint_->setText(
          tr("Learning what changes on its own\u2026 %1 s. Don't touch anything.").arg(secs, 0, 'f', 0));
      break;
    case HuntPhase::Watch:
      hunt_hint_->setText(tr("Watching\u2026 %1 s. Do one thing now: new bits rise to the top.").arg(secs, 0, 'f', 0));
      break;
    default: hunt_hint_->setText(tr("Baseline first (car still), then watch while you do one thing.")); break;
  }
  model_->setNewBitsFirst(phase == HuntPhase::Watch);
  if (phase == HuntPhase::Idle) {
    hunt_timer_->stop();
  } else if (!hunt_timer_->isActive()) {
    hunt_timer_->start();
  }
}

void MessageList::setupConnections() {
  connect(menu_, &QMenu::aboutToShow, this, &MessageList::onMenuAboutToShow);
  connect(header_, &MessageHeader::customContextMenuRequested, this, &MessageList::onHeaderContextMenuRequested);
  connect(table_->horizontalScrollBar(), &QScrollBar::valueChanged, header_, &MessageHeader::updateHeaderPositions);
  connect(&StreamManager::instance(), &StreamManager::snapshotsUpdated, model_, &MessageModel::onSnapshotsUpdated);
  connect(&StreamManager::instance(), &StreamManager::streamChanged, this, &MessageList::resetState);
  connect(&StreamManager::instance(), &StreamManager::huntChanged, this, &MessageList::updateHuntBar);
  connect(GetDBC(), &dbc::Manager::DBCFileChanged, model_, &MessageModel::rebuild);
  connect(UndoStack::instance(), &QUndoStack::indexChanged, model_, &MessageModel::rebuild);
  connect(table_->selectionModel(), &QItemSelectionModel::currentChanged, this, &MessageList::onCurrentChanged);
  connect(model_, &MessageModel::modelReset, this, [this]() {
    if (current_msg_id_) {
      selectMessageForced(*current_msg_id_, true);
    }
    updateTitle();
  });
}

void MessageList::suppressHighlighted(bool suppress) {
  int n = 0;
  if (suppress) {
    n = StreamManager::stream()->suppressHighlighted();
  } else {
    StreamManager::stream()->clearSuppressed();
  }
  unmute_all_btn_->setText(n > 0 ? tr("Unmute (%1 bits)").arg(n) : tr("Unmute All"));
  unmute_all_btn_->setEnabled(n > 0);
}

void MessageList::selectMessageForced(const MessageId& msg_id, bool force) {
  if (!force && current_msg_id_ && *current_msg_id_ == msg_id) return;

  int row = model_->getRowForMessageId(msg_id);
  if (row != -1) {
    QModelIndex index = model_->index(row, 0);
    table_->setCurrentIndex(index);
    table_->scrollTo(index, QAbstractItemView::PositionAtCenter);
  }
}

void MessageList::resetState() {
  current_msg_id_.reset();
  if (table_->selectionModel()) {
    table_->selectionModel()->clearSelection();
    table_->selectionModel()->clearCurrentIndex();
  }
  model_->rebuild();

  unmute_all_btn_->setText(tr("Unmute All"));
  unmute_all_btn_->setEnabled(false);
  updateHuntBar();

  updateTitle();
  table_->scrollToTop();
}

void MessageList::updateTitle() {
  emit titleChanged(tr("%1 Messages (%2 DBC Messages, %3 Signals)")
                        .arg(model_->rowCount())
                        .arg(model_->getDbcMessageCount())
                        .arg(model_->getSignalCount()));
}

void MessageList::onCurrentChanged(const QModelIndex& current) {
  auto* item = model_->getItem(current);
  if (item && (!current_msg_id_ || item->id != *current_msg_id_)) {
    current_msg_id_ = item->id;
    emit msgSelectionChanged(*current_msg_id_);
  }
}

void MessageList::onHeaderContextMenuRequested(const QPoint& pos) { menu_->exec(header_->mapToGlobal(pos)); }

void MessageList::onMenuAboutToShow() {
  menu_->clear();
  for (int i = 0; i < header_->count(); ++i) {
    int logical_index = header_->logicalIndex(i);
    auto action = menu_->addAction(model_->headerData(logical_index, Qt::Horizontal).toString(),
                                  [=, this](bool checked) { header_->setSectionHidden(logical_index, !checked); });
    action->setCheckable(true);
    action->setChecked(!header_->isSectionHidden(logical_index));
    // Can't hide the name column
    action->setEnabled(logical_index > 0);
  }
  menu_->addSeparator();

  auto* action = menu_->addAction(tr("Show inactive Messages"), model_, &MessageModel::setInactiveMessagesVisible);
  action->setCheckable(true);
  action->setChecked(model_->isInactiveMessagesVisible());
}
