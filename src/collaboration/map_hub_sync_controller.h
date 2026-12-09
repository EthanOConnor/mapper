/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#ifndef OPENORIENTEERING_MAP_HUB_SYNC_CONTROLLER_H
#define OPENORIENTEERING_MAP_HUB_SYNC_CONTROLLER_H

#include <functional>

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QVector>


#include "collaboration/managed_map_workspace.h"
#include "collaboration/map_merge.h"

class QTimer;

namespace OpenOrienteering {

class Map;
class MapHubApiClient;

/**
 * Keeps a durable native OMAP snapshot available to the user's other devices.
 *
 * Complete files are the synchronization unit. When another device of the
 * same account saved a newer file and this device has nothing unsent, the
 * controller fast-forwards: it downloads that file, makes it the open .omap
 * and asks the window to reload it. When both devices changed the map, it
 * merges the two files against the version they last shared (MapMerge):
 * edits to different objects combine silently, objects both changed are
 * offered as a choice (conflictsFound), and only changes that cannot be
 * merged object by object stop sync with both files kept.
 */
class MapHubSyncController final : public QObject {
  Q_OBJECT
public:
  enum class State {
    Disconnected,
    Watching,
    SavingLocally,
    SavedLocally,
    Syncing,
    Synced,
    WaitingForNetwork,
    UpstreamChanged,
    ActionRequired,
  };
  Q_ENUM(State)

  using RevisionProvider = std::function<quint64()>;
  using SnapshotProvider = std::function<bool(
      const QString &destination, quint64 *staged_revision, QString *error)>;
  using WorkingCopyCommitter = std::function<bool(
      const QString &snapshot_path, qint64 expected_size, QString *error)>;
  /// Replaces the open map with the committed working copy, keeping the view.
  using WorkingCopyReloader = std::function<void(const QString &snapshot_path)>;
  /// True while a drawing or edit is under way and the map must not be
  /// replaced.
  using EditingProbe = std::function<bool()>;

  explicit MapHubSyncController(QObject *parent = nullptr);
  ~MapHubSyncController() override;

  void configure(const ManagedMapWorkspace &workspace, Map *map,
                 RevisionProvider revision_provider,
                 SnapshotProvider snapshot_provider,
                 WorkingCopyCommitter working_copy_committer = {});
  void clear();
  /// Kept across configure() and clear().
  void setWorkingCopyReloader(WorkingCopyReloader reloader) {
    working_copy_reloader = std::move(reloader);
  }
  /// Kept across configure() and clear().
  void setEditingProbe(EditingProbe probe) { editing_probe = std::move(probe); }
  void applicationBecameActive();
  void applicationWillResignActive();
  /// Asks Map Studio for a newer version now, without saving anything.
  void checkNow();
  void savedExplicitly();
  State state() const noexcept { return current_state; }
  QString stateText() const { return state_text; }
  bool checkpointFileVersion(QString *version_id);
  /// Continues a merge after conflictsFound with a choice for each object.
  void resolveConflicts(const QHash<QString, MapMergeSide> &resolutions);
  /// Abandons a merge after conflictsFound; both versions stay as they are.
  void declineConflicts();

signals:
  void stateChanged(OpenOrienteering::MapHubSyncController::State state,
                    const QString &text);
  void upstreamChangeDetected(const QString &message);
  /// Some objects were changed on both devices; answer with
  /// resolveConflicts() or declineConflicts().
  void conflictsFound(const QVector<OpenOrienteering::MapMergeConflict> &conflicts,
                      const QString &other_device);

private:
  void observeRevision();
  void stageAndUpload();
  void uploadStagedFile(const QString &path, const QString &sha256,
                        qint64 size_bytes, quint64 map_revision);
  void pollFileState();
  void adoptRemoteRecord(const QJsonObject &current);
  void fastForward(const QJsonObject &current);
  void finishFastForward(const QJsonObject &current, const QString &path);
  void finishMerge(const QJsonObject &current, const QString &path);
  bool editingNow() const { return editing_probe && editing_probe(); }
  void stopForDivergence(const QString &reason = {});
  void reconcile(const QJsonObject &remote);
  void runMerge(const QHash<QString, MapMergeSide> &resolutions);
  void uploadMerged();
  QString baseSnapshotPath() const;
  QString handoffDirectory() const;
  QString snapshotPath(const QString &sha256) const;
  bool hasUnsentEdits(QString *local_sha = nullptr) const;
  void removeStaleSnapshots();
  void setState(State state, const QString &text);
  bool commitWorkingCopy(const QString &snapshot_path, qint64 expected_size,
                         QString *error = nullptr);
  bool editable() const;
  bool saveWorkspace();

  ManagedMapWorkspace workspace;
  Map *map = nullptr;
  RevisionProvider revision_provider;
  SnapshotProvider snapshot_provider;
  WorkingCopyCommitter working_copy_committer;
  WorkingCopyReloader working_copy_reloader;
  EditingProbe editing_probe;
  QTimer *watch_timer;
  QTimer *stage_timer;
  QTimer *retry_timer;
  QTimer *poll_timer;
  MapHubApiClient *request_client = nullptr;
  quint64 observed_revision = 0;
  quint64 staged_revision = 0;
  bool upload_pending = false;
  bool poll_pending = false;
  bool fast_forward_pending = false;
  bool reconcile_pending = false;
  struct PendingMerge {
    QString base_path;
    QString local_path;
    QString remote_path;
    QString merged_path;
    QJsonObject remote;
    QString device;
    quint64 local_revision = 0;
    MapMergeResult result;
  } merge;
  /// The version a merge produced while this device kept editing: the base
  /// for the next round instead of the last exchanged file.
  QString base_override;
  int retry_attempt = 0;
  bool stopped_for_conflict = false;
  QString staged_path;
  QString staged_sha256;
  State current_state = State::Disconnected;
  QString state_text;
};

} // namespace OpenOrienteering

#endif
