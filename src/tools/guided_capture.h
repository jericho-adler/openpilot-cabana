#pragma once

#include <QDialog>
#include <QElapsedTimer>
#include <QMap>
#include <QStringList>
#include <vector>

#include "tools/guided_analysis.h"

class QCheckBox;
class QLabel;
class QProgressBar;
class QPushButton;
class QStackedWidget;
class QTimer;
class QTreeWidget;
class QVBoxLayout;

// Guided Capture: walks the user through one action at a time (hands off, then the action
// three times with a pause after each), records when each step began and ended, saves the
// frames and the steps, and finds the bits that follow the steps.
class GuidedCaptureDlg : public QDialog {
  Q_OBJECT

 public:
  GuidedCaptureDlg(QWidget* parent);
  ~GuidedCaptureDlg() override;

 signals:
  void openMessage(const MessageId& id);

 protected:
  void closeEvent(QCloseEvent* event) override;
  void reject() override { close(); }  // Escape asks too, while a capture runs

 private:
  struct StepDef {
    QString text;
    double secs = 0;  // 0: wait for Next, for things nobody can time
    bool is_do = false;
  };
  struct Item {
    QString id, name;
    QStringList signal_names;  // the names it is saved under; the item is mapped once one exists
    QString before;            // what has to be true before starting
    std::vector<StepDef> steps;
    bool custom = false;
    QString do_text, undo_text;  // custom items only
  };
  struct Capture {
    std::vector<guided::Step> steps;
    QString log_file, json_file;
    int frames = 0;
  };

  QWidget* createItemsPage();
  QWidget* createRunnerPage();
  QWidget* createResultsPage();
  void loadItems();
  void refreshItems();
  void updateButtons();
  const Item* selectedItem() const;

  void startCapture();
  void beginStep(int index);
  void tick();
  void nextStep();
  void finishCapture();
  void stopCapture();
  QString saveCapture(const Item& item, Capture& cap);
  void showResults(const QString& item_id);

  void addCustom();
  void removeCustom();
  void saveCustomItems();

  std::vector<Item> items_;
  QMap<QString, Capture> captures_;

  // the capture in progress
  int running_ = -1;  // index into items_
  int step_ = -1;
  double step_until_ = 0;  // on clock_, in seconds; 0 while waiting for Next
  double step_secs_ = 0;
  std::vector<guided::Step> rec_steps_;
  QElapsedTimer clock_;

  QStackedWidget* pages_;
  // items
  QTreeWidget* tree_;
  QPushButton *record_btn_, *find_btn_, *remove_btn_;
  QCheckBox* beep_;
  QLabel* folder_label_;
  QTimer* refresh_timer_;
  // runner
  QLabel *run_item_, *run_step_, *run_text_, *run_count_;
  QProgressBar* run_bar_;
  QPushButton* next_btn_;
  QTimer* step_timer_;
  // results
  QLabel *res_title_, *res_summary_;
  QVBoxLayout* res_list_;
};
