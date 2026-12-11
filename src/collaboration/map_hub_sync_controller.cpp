/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#include "map_hub_sync_controller.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QUrl>

#include <algorithm>
#include <QSaveFile>
#include <QSysInfo>
#include <QTimer>
#include <QUuid>

#include "collaboration/map_hub_api_client.h"
#include "collaboration/map_hub_credentials.h"
#include "collaboration/map_hub_sync_queue.h"

namespace OpenOrienteering {

namespace {

constexpr auto watch_interval_ms = 500;
constexpr auto stage_idle_ms = 1500;
constexpr auto retry_interval_ms = 5000;
constexpr auto max_retry_interval_ms = 60000;
constexpr auto poll_interval_ms = 5000;

bool retryable(const MapHubApiClient::Error &error) {
  return error.http_status == 0 || error.http_status == 408 ||
         error.http_status == 429 || error.http_status >= 500;
}

QString uploadKey(const QString &workspace_id, const QString &base_version_id,
                  const QString &sha256) {
  // Deterministic, so a retry after a lost response replays the same upload.
  static const QUuid name_space(
      QStringLiteral("6c1f3e2a-8d4b-5c7e-9a1f-2b3c4d5e6f70"));
  const auto material = workspace_id + QLatin1Char('|') + base_version_id +
                        QLatin1Char('|') + sha256;
  return QUuid::createUuidV5(name_space, material)
      .toString(QUuid::WithoutBraces);
}

bool copyFileAtomically(const QString &source_path,
                        const QString &destination_path, qint64 expected_size) {
  QFile source(source_path);
  QSaveFile destination(destination_path);
  if (!source.open(QIODevice::ReadOnly) ||
      !destination.open(QIODevice::WriteOnly))
    return false;
  QByteArray buffer(1024 * 1024, Qt::Uninitialized);
  qint64 copied = 0;
  while (!source.atEnd()) {
    const auto read = source.read(buffer.data(), buffer.size());
    if (read <= 0 || destination.write(buffer.constData(), read) != read)
      return false;
    copied += read;
  }
  return copied == expected_size && destination.commit();
}

bool ensureSnapshotCopy(const QString &source_path,
                        const QString &destination_path) {
  if (source_path.isEmpty() || destination_path.isEmpty())
    return false;
  const QFileInfo source_info(source_path);
  if (!source_info.exists() || source_info.size() <= 0)
    return false;
  const QFileInfo dest_info(destination_path);
  if (dest_info.exists() && dest_info.size() == source_info.size())
    return true;
  if (!QDir().mkpath(dest_info.absolutePath()))
    return false;
  return copyFileAtomically(source_path, destination_path, source_info.size());
}

} // namespace

MapHubSyncController::MapHubSyncController(QObject *parent)
    : QObject(parent), watch_timer(new QTimer(this)),
      stage_timer(new QTimer(this)), retry_timer(new QTimer(this)),
      poll_timer(new QTimer(this)) {
  watch_timer->setInterval(watch_interval_ms);
  stage_timer->setSingleShot(true);
  retry_timer->setSingleShot(true);
  poll_timer->setInterval(poll_interval_ms);
  connect(watch_timer, &QTimer::timeout, this,
          &MapHubSyncController::observeRevision);
  connect(stage_timer, &QTimer::timeout, this,
          &MapHubSyncController::stageAndUpload);
  connect(retry_timer, &QTimer::timeout, this,
          &MapHubSyncController::stageAndUpload);
  connect(poll_timer, &QTimer::timeout, this,
          &MapHubSyncController::pollFileState);
}

MapHubSyncController::~MapHubSyncController() = default;

void MapHubSyncController::configure(const ManagedMapWorkspace &new_workspace,
                                     Map *new_map,
                                     RevisionProvider new_revision_provider,
                                     SnapshotProvider new_snapshot_provider,
                                     WorkingCopyCommitter
                                         new_working_copy_committer) {
  clear();
  if (!new_workspace.isValid() || !new_map || !new_revision_provider ||
      !new_snapshot_provider)
    return;
  workspace = new_workspace;
  workspace.file_sha256 = workspace.file_sha256.toLower();
  workspace.base_sha256 = workspace.base_sha256.toLower();
  workspace.active_sha256 = workspace.active_sha256.toLower();
  map = new_map;
  revision_provider = std::move(new_revision_provider);
  snapshot_provider = std::move(new_snapshot_provider);
  working_copy_committer = std::move(new_working_copy_committer);
  observed_revision = revision_provider();
  staged_revision = observed_revision;
  workspace.file_protocol = ManagedMapWorkspace::map_studio_file_protocol;
  if (QUuid(workspace.client_instance_id).isNull())
    workspace.client_instance_id =
        QUuid::createUuid().toString(QUuid::WithoutBraces);
  saveWorkspace();
  // Edits saved while offline, or before the app was closed, are in the file
  // but not on Map Studio yet.
  QString local_sha;
  const bool unsent = hasUnsentEdits(&local_sha);
  // The version this device last exchanged is the base for merging later
  // edits from Map Studio or another collaborator; a file opened from Map
  // Studio (either an existing working file or its published base revision)
  // is that version.
  const bool matches_base_revision =
      workspace.file_sha256.isEmpty() && !workspace.base_sha256.isEmpty() &&
      local_sha == workspace.base_sha256;
  if (!unsent || matches_base_revision)
    ensureSnapshotCopy(workspace.local_map_path, baseSnapshotPath());
  if (unsent)
    setState(State::Watching, tr("Saved on this device"));
  else
    setState(State::Synced, tr("Synced with Map Studio"));
  watch_timer->start();
  poll_timer->start();
  pollFileState();
  if (unsent)
    stage_timer->start(0);
}

void MapHubSyncController::clear() {
  for (auto *timer : {watch_timer, stage_timer, retry_timer, poll_timer})
    timer->stop();
  if (request_client) {
    request_client->deleteLater();
    request_client = nullptr;
  }
  workspace = {};
  map = nullptr;
  revision_provider = {};
  snapshot_provider = {};
  working_copy_committer = {};
  observed_revision = 0;
  staged_revision = 0;
  upload_pending = false;
  poll_pending = false;
  fast_forward_pending = false;
  reconcile_pending = false;
  merge = {};
  base_override.clear();
  retry_attempt = 0;
  stopped_for_conflict = false;
  staged_path.clear();
  staged_sha256.clear();
  setState(State::Disconnected, {});
}

void MapHubSyncController::applicationBecameActive() {
  if (!workspace.isValid())
    return;
  watch_timer->start();
  poll_timer->start();
  pollFileState();
  if (!staged_path.isEmpty())
    stage_timer->start(0);
}

void MapHubSyncController::checkNow() {
  if (workspace.isValid())
    pollFileState();
}

void MapHubSyncController::applicationWillResignActive() {
  if (!workspace.isValid())
    return;
  observeRevision();
  if (!upload_pending && !stopped_for_conflict)
    stageAndUpload();
}

void MapHubSyncController::savedExplicitly() {
  if (!workspace.isValid())
    return;
  observed_revision = revision_provider ? revision_provider() : 0;
  stage_timer->start(0);
}

void MapHubSyncController::observeRevision() {
  if (!editable() || !revision_provider)
    return;
  const auto revision = revision_provider();
  if (!revision || revision == observed_revision)
    return;
  observed_revision = revision;
  setState(State::SavedLocally, tr("Saved on this device"));
  stage_timer->start(stage_idle_ms);
}

void MapHubSyncController::stageAndUpload() {
  stage_timer->stop();
  if (!editable() || upload_pending || fast_forward_pending ||
      reconcile_pending || stopped_for_conflict || !snapshot_provider)
    return;
  // Retrying an upload: when nothing changed since the last staging and the
  // open file already holds that snapshot, send it again without re-exporting.
  if (!staged_path.isEmpty() && staged_sha256 != workspace.file_sha256 &&
      revision_provider && revision_provider() == staged_revision &&
      QFileInfo::exists(staged_path)) {
    QString hash_error;
    if (MapHubApiClient::sha256ForFile(workspace.local_map_path, &hash_error)
            .toLower() == staged_sha256) {
      uploadStagedFile(staged_path, staged_sha256, QFileInfo(staged_path).size(),
                       staged_revision);
      return;
    }
  }
  const auto directory =
      handoffDirectory();
  if (directory.isEmpty() || !QDir().mkpath(directory)) {
    setState(State::ActionRequired,
             tr("Your map is safe, but Mapper could not create its local "
                "handoff folder."));
    return;
  }
  const auto temporary_path =
      QDir(directory).filePath(QStringLiteral("handoff-staging.omap"));
  quint64 snapshot_revision = 0;
  QString error;
  setState(State::SavingLocally, tr("Saving on this device…"));
  if (!snapshot_provider(temporary_path, &snapshot_revision, &error)) {
    setState(State::SavedLocally,
             error.isEmpty() ? tr("Saved on this device — upload will retry")
                             : error);
    retry_timer->start(retry_interval_ms);
    return;
  }
  const auto sha256 =
      MapHubApiClient::sha256ForFile(temporary_path, &error).toLower();
  const auto size_bytes = QFileInfo(temporary_path).size();
  const auto final_path =
      snapshotPath(sha256);
  if (sha256.size() != 64 || size_bytes <= 0 || final_path.isEmpty()) {
    setState(State::ActionRequired,
             error.isEmpty() ? tr("Your map is safe, but its handoff copy "
                                  "could not be verified.")
                             : error);
    return;
  }
  if (temporary_path != final_path) {
    if (!QFileInfo::exists(final_path) &&
        !QFile::copy(temporary_path, final_path)) {
      setState(
          State::ActionRequired,
          tr("Your map is safe, but its handoff copy could not be preserved."));
      return;
    }
    QFile::remove(temporary_path);
  }
  staged_path = final_path;
  staged_sha256 = sha256;
  staged_revision = snapshot_revision;
  QString working_copy_error;
  if (!commitWorkingCopy(final_path, size_bytes, &working_copy_error)) {
    setState(State::SavedLocally,
             working_copy_error.isEmpty()
                 ? tr("Saved on this device — finishing the open file will retry")
                 : working_copy_error);
    retry_timer->start(retry_interval_ms);
    return;
  }
  if (workspace.file_sha256 == sha256 && !workspace.file_version_id.isEmpty()) {
    setState(State::Synced, tr("Synced with Map Studio"));
    return;
  }
  uploadStagedFile(final_path, sha256, size_bytes, snapshot_revision);
}

void MapHubSyncController::uploadStagedFile(const QString &path,
                                            const QString &sha256,
                                            qint64 size_bytes,
                                            quint64 map_revision) {
  const auto credential = MapHubCredentials::readToken(workspace.server_url);
  if (!credential || credential.token.isEmpty()) {
    setState(State::WaitingForNetwork,
             tr("Saved on this device — reconnect Map Studio to share it"));
    return;
  }
  request_client =
      new MapHubApiClient(workspace.server_url, credential.token, this);
  upload_pending = true;
  setState(State::Syncing, tr("Syncing changes with Map Studio…"));
  const auto expected_workspace_id = workspace.workspace_id;
  request_client->uploadWorkingFile(
      workspace.workspace_id, path, workspace.file_version_id,
      workspace.base_revision_id, sha256, QSysInfo::machineHostName(),
      uploadKey(workspace.workspace_id, workspace.file_version_id, sha256),
      [this, expected_workspace_id, sha256, size_bytes, map_revision](
          const QJsonObject &response, const MapHubApiClient::Error &error) {
        upload_pending = false;
        if (request_client) {
          request_client->deleteLater();
          request_client = nullptr;
        }
        if (workspace.workspace_id != expected_workspace_id)
          return;
        if (error) {
          if (error.code == QLatin1String("file_version_conflict")) {
            // This device had unsent edits and Map Studio moved ahead first:
            // force an unconditional poll to fetch that version and merge.
            workspace.file_etag.clear();
            pollFileState();
          } else if (retryable(error)) {
            setState(State::WaitingForNetwork,
                     tr("Saved on this device — waiting for connection"));
            // Back off while offline: 5 s, 10 s, 20 s … up to a minute.
            const auto delay = std::min(
                max_retry_interval_ms, retry_interval_ms << std::min(retry_attempt, 4));
            ++retry_attempt;
            retry_timer->start(delay);
          } else {
            setState(State::ActionRequired,
                     error.message.isEmpty()
                         ? tr("Your map is safe on this device. Open Map Studio "
                              "to continue.")
                         : error.message);
          }
          return;
        }
        const auto current =
            response.value(QStringLiteral("working_file")).toObject();
        const auto version_id = current.value(QStringLiteral("id")).toString();
        const auto returned_sha =
            current.value(QStringLiteral("sha256")).toString().toLower();
        if (QUuid(version_id).isNull() || returned_sha != sha256) {
          setState(State::ActionRequired,
                   tr("Your map is safe on this device, but Map Studio did not "
                      "confirm the same file."));
          return;
        }
        workspace.file_protocol = ManagedMapWorkspace::map_studio_file_protocol;
        adoptRemoteRecord(current);
        workspace.file_size_bytes = size_bytes;
        workspace.last_synced_at = QDateTime::currentDateTimeUtc();
        workspace.sync_problem.clear();
        staged_revision = map_revision;
        retry_attempt = 0;
        saveWorkspace();
        removeStaleSnapshots();
        setState(State::Synced, tr("Synced with Map Studio"));
      });
}

void MapHubSyncController::pollFileState() {
  if (!workspace.isValid() || poll_pending || upload_pending ||
      fast_forward_pending || reconcile_pending || stopped_for_conflict)
    return;
  const auto credential = MapHubCredentials::readToken(workspace.server_url);
  if (!credential || credential.token.isEmpty())
    return;
  auto *client =
      new MapHubApiClient(workspace.server_url, credential.token, this);
  poll_pending = true;
  const auto expected_workspace_id = workspace.workspace_id;
  const auto sent_etag = workspace.file_etag;
  const auto poll_version_id = workspace.file_version_id;
  const auto poll_generation = workspace.file_generation;
  client->workingFile(
      workspace.workspace_id, workspace.file_etag,
      [this, client, expected_workspace_id, sent_etag, poll_version_id,
       poll_generation](
          const QJsonObject &response, const QString &etag, bool not_modified,
          const MapHubApiClient::Error &error) {
        poll_pending = false;
        client->deleteLater();
        if (workspace.workspace_id != expected_workspace_id)
          return;
        if (upload_pending || fast_forward_pending || reconcile_pending ||
            stopped_for_conflict ||
            workspace.file_version_id != poll_version_id ||
            workspace.file_generation != poll_generation)
          return;
        if (error) {
          if (retryable(error))
            setState(State::WaitingForNetwork,
                     tr("Saved on this device — waiting for connection"));
          else
            setState(State::ActionRequired, error.message);
          return;
        }
        const bool etag_invalidated =
            !sent_etag.isEmpty() && workspace.file_etag.isEmpty();
        if (not_modified) {
          if (etag_invalidated) {
            pollFileState();
            return;
          }
          if (!etag.isEmpty())
            workspace.file_etag = etag;
          saveWorkspace();
          return;
        }
        const auto current =
            response.value(QStringLiteral("working_file")).toObject();
        const auto remote_id = current.value(QStringLiteral("id")).toString();
        const auto remote_generation =
            current.value(QStringLiteral("generation")).toInteger();
        if (remote_generation > 0 && workspace.file_generation > 0 &&
            remote_generation < workspace.file_generation)
          return;
        const auto remote_sha =
            current.value(QStringLiteral("sha256")).toString().toLower();
        if (!etag.isEmpty())
          workspace.file_etag = etag;
        if (remote_id.isEmpty()) {
          saveWorkspace();
          if (workspace.file_version_id.isEmpty())
            stage_timer->start(0);
          return;
        }
        if (remote_id == workspace.file_version_id) {
          // A publish from another device or Web Studio keeps the version id
          // and moves only its base.
          adoptRemoteRecord(current);
          saveWorkspace();
          if (etag_invalidated) {
            workspace.file_etag.clear();
            pollFileState();
            return;
          }
          if (!staged_sha256.isEmpty() && staged_sha256 != remote_sha)
            return; // An upload of newer edits is still to come.
          const auto editor_unchanged =
              !revision_provider || revision_provider() == staged_revision;
          if (!editor_unchanged)
            return; // Unstaged edits are waiting for stage_timer.
          if (hasUnsentEdits()) {
            stage_timer->start(0);
            return;
          }
          setState(State::Synced, tr("Synced with Map Studio"));
          return;
        }
        QString local_sha;
        const bool unsent = hasUnsentEdits(&local_sha);
        if (!local_sha.isEmpty() && local_sha == remote_sha) {
          adoptRemoteRecord(current);
          workspace.sync_problem.clear();
          const auto base = baseSnapshotPath();
          if (ensureSnapshotCopy(workspace.local_map_path, base)) {
            staged_path = base;
            staged_sha256 = remote_sha;
          }
          saveWorkspace();
          removeStaleSnapshots();
          setState(State::Synced, tr("Synced with Map Studio"));
          return;
        }
        if (!unsent) {
          fastForward(current);
          return;
        }
        reconcile(current);
      });
}

void MapHubSyncController::adoptRemoteRecord(const QJsonObject &current) {
  const auto id = current.value(QStringLiteral("id")).toString();
  if (!id.isEmpty()) {
    workspace.file_version_id = id;
    workspace.file_generation =
        current.value(QStringLiteral("generation")).toInteger();
    workspace.file_sha256 =
        current.value(QStringLiteral("sha256")).toString().toLower();
    workspace.file_size_bytes =
        current.value(QStringLiteral("size_bytes")).toInteger();
    workspace.file_download_url =
        current.value(QStringLiteral("download_url")).toString();
  }
  const auto base_id =
      current.value(QStringLiteral("base_revision_id")).toString();
  if (base_id.isEmpty() || base_id == workspace.base_revision_id)
    return;
  // Another device published: the work now continues from that revision.
  workspace.base_revision_id = base_id;
  workspace.base_revision_number = 0;
  workspace.base_sha256.clear();
  workspace.active_revision_id = base_id;
  workspace.active_revision_number = 0;
  workspace.active_sha256.clear();
  const auto credential = MapHubCredentials::readToken(workspace.server_url);
  if (!credential || credential.token.isEmpty())
    return;
  auto *client =
      new MapHubApiClient(workspace.server_url, credential.token, this);
  const auto expected_workspace_id = workspace.workspace_id;
  client->mapDetails(
      workspace.workspace_id,
      [this, client, expected_workspace_id, base_id](
          const QJsonObject &response, const MapHubApiClient::Error &error) {
        client->deleteLater();
        if (error || workspace.workspace_id != expected_workspace_id ||
            workspace.base_revision_id != base_id)
          return;
        auto applyRevision = [&](const QJsonObject &revision) {
          if (revision.value(QStringLiteral("id")).toString() != base_id)
            return false;
          workspace.base_revision_number =
              revision.value(QStringLiteral("number")).toInt();
          workspace.base_sha256 =
              revision.value(QStringLiteral("sha256")).toString().toLower();
          workspace.active_revision_number = workspace.base_revision_number;
          workspace.active_sha256 = workspace.base_sha256;
          saveWorkspace();
          return true;
        };
        bool applied = false;
        for (const auto value :
             response.value(QStringLiteral("revisions")).toArray()) {
          if (applyRevision(value.toObject())) {
            applied = true;
            break;
          }
        }
        if (!applied)
          applyRevision(response.value(QStringLiteral("map"))
                            .toObject()
                            .value(QStringLiteral("current_revision"))
                            .toObject());
      });
}

void MapHubSyncController::fastForward(const QJsonObject &current) {
  if (fast_forward_pending)
    return;
  const auto remote_sha =
      current.value(QStringLiteral("sha256")).toString().toLower();
  const auto remote_size =
      current.value(QStringLiteral("size_bytes")).toInteger(-1);
  const auto url =
      QUrl(current.value(QStringLiteral("download_url")).toString());
  const auto destination =
      snapshotPath(remote_sha);
  const auto credential = MapHubCredentials::readToken(workspace.server_url);
  if (destination.isEmpty() || remote_size < 1 || !url.isValid() ||
      url.isEmpty() || !credential || credential.token.isEmpty() ||
      !QDir().mkpath(QFileInfo(destination).absolutePath())) {
    stopForDivergence();
    return;
  }
  auto device = current.value(QStringLiteral("device_name")).toString();
  if (device.isEmpty())
    device = tr("Map Studio");
  auto *client =
      new MapHubApiClient(workspace.server_url, credential.token, this);
  fast_forward_pending = true;
  setState(State::Syncing, tr("Getting latest edits from %1…").arg(device));
  const auto expected_workspace_id = workspace.workspace_id;
  client->downloadArtifact(
      url, remote_sha, remote_size, destination,
      [this, client, expected_workspace_id, current](
          const QString &path, const MapHubApiClient::Error &error) {
        client->deleteLater();
        if (workspace.workspace_id != expected_workspace_id)
          return;
        if (error) {
          fast_forward_pending = false;
          // Clear the unapplied ETag so the next poll fetches and retries.
          workspace.file_etag.clear();
          setState(retryable(error) ? State::WaitingForNetwork
                                    : State::ActionRequired,
                   retryable(error)
                       ? tr("Saved on this device — waiting for connection")
                       : error.message);
          return;
        }
        finishFastForward(current, path);
      });
}

void MapHubSyncController::finishFastForward(const QJsonObject &current,
                                             const QString &path) {
  // Never replace the map in the middle of a drawing or edit.
  if (editingNow()) {
    const auto expected_workspace_id = workspace.workspace_id;
    QTimer::singleShot(500, this, [this, current, path, expected_workspace_id] {
      if (workspace.workspace_id == expected_workspace_id && fast_forward_pending)
        finishFastForward(current, path);
    });
    return;
  }
  fast_forward_pending = false;
  // Edits made here meanwhile are merged instead of overwritten.
  if (hasUnsentEdits()) {
    reconcile(current);
    return;
  }
  auto device = current.value(QStringLiteral("device_name")).toString();
  if (device.isEmpty())
    device = tr("Map Studio");
  const auto remote_sha =
      current.value(QStringLiteral("sha256")).toString().toLower();
  const auto remote_size = current.value(QStringLiteral("size_bytes")).toInteger();
  QString commit_error;
  if (!commitWorkingCopy(path, remote_size, &commit_error)) {
    workspace.file_etag.clear();
    setState(State::ActionRequired,
             commit_error.isEmpty()
                 ? tr("The latest edits from %1 are downloaded, but "
                      "Mapper could not open them.")
                       .arg(device)
                 : commit_error);
    return;
  }
  adoptRemoteRecord(current);
  workspace.last_synced_at = QDateTime::currentDateTimeUtc();
  workspace.sync_problem.clear();
  saveWorkspace();
  staged_path = path;
  staged_sha256 = remote_sha;
  removeStaleSnapshots();
  setState(State::Synced,
           tr("Updated with latest edits from %1").arg(device));
  // Last: the window replaces its map and reconfigures this controller.
  if (working_copy_reloader)
    working_copy_reloader(path);
}

QString MapHubSyncController::handoffDirectory() const {
  // One folder per local copy: two copies of a map on one device must not
  // delete each other's snapshots.
  const auto directory = MapHubSyncQueue::workspaceDirectory(workspace.workspace_id);
  if (directory.isEmpty() || workspace.local_map_path.isEmpty())
    return directory;
  const auto key = QCryptographicHash::hash(workspace.local_map_path.toUtf8(),
                                            QCryptographicHash::Sha256)
                       .toHex()
                       .left(16);
  return QDir(directory).filePath(QString::fromLatin1(key));
}

QString MapHubSyncController::snapshotPath(const QString &sha256) const {
  const auto directory = handoffDirectory();
  if (directory.isEmpty() || sha256.size() != 64)
    return {};
  return QDir(directory).filePath(QStringLiteral("snapshot-%1.omap").arg(sha256));
}

QString MapHubSyncController::baseSnapshotPath() const {
  if (!base_override.isEmpty())
    return base_override;
  if (!workspace.file_sha256.isEmpty())
    return snapshotPath(workspace.file_sha256);
  return snapshotPath(workspace.base_sha256);
}

void MapHubSyncController::reconcile(const QJsonObject &remote) {
  if (reconcile_pending)
    return;
  const auto base_path = baseSnapshotPath();
  const auto remote_sha =
      remote.value(QStringLiteral("sha256")).toString().toLower();
  const auto remote_size = remote.value(QStringLiteral("size_bytes")).toInteger(-1);
  const auto url = QUrl(remote.value(QStringLiteral("download_url")).toString());
  const auto destination =
      snapshotPath(remote_sha);
  const auto credential = MapHubCredentials::readToken(workspace.server_url);
  if (base_path.isEmpty() || !QFileInfo::exists(base_path) ||
      destination.isEmpty() || remote_size < 1 || !url.isValid() ||
      url.isEmpty() || !credential || credential.token.isEmpty() ||
      !snapshot_provider) {
    // Without the version both devices last shared, only a whole-file choice
    // is safe.
    stopForDivergence();
    return;
  }
  QDir().mkpath(QFileInfo(destination).absolutePath());
  merge = {};
  merge.base_path = base_path;
  merge.remote = remote;
  merge.device = remote.value(QStringLiteral("device_name")).toString();
  if (merge.device.isEmpty())
    merge.device = tr("Map Studio");
  reconcile_pending = true;
  setState(State::Syncing,
           tr("Combining your edits with those from %1…").arg(merge.device));
  auto *client =
      new MapHubApiClient(workspace.server_url, credential.token, this);
  const auto expected_workspace_id = workspace.workspace_id;
  client->downloadArtifact(
      url, remote_sha, remote_size, destination,
      [this, client, expected_workspace_id](const QString &path,
                                            const MapHubApiClient::Error &error) {
        client->deleteLater();
        if (workspace.workspace_id != expected_workspace_id || !reconcile_pending)
          return;
        if (error) {
          reconcile_pending = false;
          // Clear the unapplied ETag so the next poll fetches and retries.
          workspace.file_etag.clear();
          setState(retryable(error) ? State::WaitingForNetwork
                                    : State::ActionRequired,
                   retryable(error)
                       ? tr("Saved on this device — waiting for connection")
                       : error.message);
          return;
        }
        // Keep both versions as they were before the merge.
        const auto directory = QDir(
            handoffDirectory())
            .filePath(QStringLiteral("merges/%1").arg(
                QDateTime::currentDateTimeUtc().toString(
                    QStringLiteral("yyyyMMdd-HHmmss-zzz"))));
        QString error_text;
        merge.remote_path = QDir(directory).filePath(QStringLiteral("other-device.omap"));
        merge.local_path = QDir(directory).filePath(QStringLiteral("this-device.omap"));
        merge.merged_path = QDir(directory).filePath(QStringLiteral("combined.omap"));
        if (!QDir().mkpath(directory) || !QFile::copy(path, merge.remote_path) ||
            !snapshot_provider(merge.local_path, &merge.local_revision, &error_text)) {
          reconcile_pending = false;
          workspace.file_etag.clear();
          setState(State::ActionRequired,
                   error_text.isEmpty()
                       ? tr("Your map is safe, but Mapper could not prepare "
                            "to combine it with the other device's edits.")
                       : error_text);
          return;
        }
        // Keep the last few merges only.
        auto merges = QDir(QFileInfo(directory).absolutePath());
        const auto old = merges.entryList(QDir::Dirs | QDir::NoDotAndDotDot,
                                          QDir::Name | QDir::Reversed);
        for (int i = 10; i < old.size(); ++i)
          QDir(merges.filePath(old[i])).removeRecursively();
        runMerge({});
      });
}

void MapHubSyncController::runMerge(
    const QHash<QString, MapMergeSide> &resolutions) {
  merge.result = MapMerge::merge(merge.base_path, merge.local_path,
                                 merge.remote_path, merge.merged_path,
                                 resolutions, workspace.local_map_path);
  switch (merge.result.outcome) {
  case MapMergeResult::Outcome::NotMergeable:
    reconcile_pending = false;
    stopForDivergence(merge.result.reason);
    return;
  case MapMergeResult::Outcome::Conflicts: {
    stopped_for_conflict = true;
    workspace.sync_problem = QStringLiteral("merge_conflicts");
    saveWorkspace();
    const auto count = int(merge.result.conflicts.size());
    const auto message =
        tr("%n object(s) changed on both devices. Choose which version to keep.",
           nullptr, count);
    setState(State::UpstreamChanged, message);
    emit conflictsFound(merge.result.conflicts, merge.device);
    return;
  }
  case MapMergeResult::Outcome::Merged:
    uploadMerged();
    return;
  }
}

void MapHubSyncController::resolveConflicts(
    const QHash<QString, MapMergeSide> &resolutions) {
  if (!reconcile_pending)
    return;
  stopped_for_conflict = false;
  runMerge(resolutions);
}

void MapHubSyncController::declineConflicts() {
  if (!reconcile_pending)
    return;
  reconcile_pending = false;
  stopForDivergence();
}

void MapHubSyncController::uploadMerged() {
  QString error;
  const auto sha256 =
      MapHubApiClient::sha256ForFile(merge.merged_path, &error).toLower();
  const auto credential = MapHubCredentials::readToken(workspace.server_url);
  if (sha256.size() != 64 || !credential || credential.token.isEmpty()) {
    reconcile_pending = false;
    stopForDivergence();
    return;
  }
  const auto remote_id = merge.remote.value(QStringLiteral("id")).toString();
  auto remote_base =
      merge.remote.value(QStringLiteral("base_revision_id")).toString();
  if (remote_base.isEmpty())
    remote_base = workspace.base_revision_id;
  request_client =
      new MapHubApiClient(workspace.server_url, credential.token, this);
  upload_pending = true;
  const auto expected_workspace_id = workspace.workspace_id;
  request_client->uploadWorkingFile(
      workspace.workspace_id, merge.merged_path, remote_id, remote_base, sha256,
      QSysInfo::machineHostName(),
      uploadKey(workspace.workspace_id, remote_id, sha256),
      [this, expected_workspace_id, sha256](const QJsonObject &response,
                                            const MapHubApiClient::Error &error) {
        upload_pending = false;
        if (request_client) {
          request_client->deleteLater();
          request_client = nullptr;
        }
        if (workspace.workspace_id != expected_workspace_id || !reconcile_pending)
          return;
        if (error) {
          reconcile_pending = false;
          if (error.code == QLatin1String("file_version_conflict")) {
            // Map Studio moved ahead again meanwhile: force an unconditional
            // poll to fetch that version and merge.
            workspace.file_etag.clear();
            pollFileState();
          } else if (retryable(error)) {
            workspace.file_etag.clear();
            setState(State::WaitingForNetwork,
                     tr("Saved on this device — waiting for connection"));
          } else {
            setState(State::ActionRequired, error.message);
          }
          return;
        }
        const auto current =
            response.value(QStringLiteral("working_file")).toObject();
        if (current.value(QStringLiteral("sha256")).toString().toLower() != sha256) {
          reconcile_pending = false;
          setState(State::ActionRequired,
                   tr("Your map is safe on this device, but Map Studio did not "
                      "confirm the same file."));
          return;
        }
        const auto final_path =
            snapshotPath(sha256);
        ensureSnapshotCopy(merge.merged_path, final_path);
        // The record follows only once the open file holds the merged map
        // (finishMerge): until then a restart simply merges again.
        finishMerge(current, final_path);
      });
}

void MapHubSyncController::finishMerge(const QJsonObject &current,
                                       const QString &path) {
  if (editingNow()) {
    const auto expected_workspace_id = workspace.workspace_id;
    QTimer::singleShot(500, this, [this, current, path, expected_workspace_id] {
      if (workspace.workspace_id == expected_workspace_id && reconcile_pending)
        finishMerge(current, path);
    });
    return;
  }
  reconcile_pending = false;
  if (revision_provider && revision_provider() != merge.local_revision) {
    // This device kept editing while the merge ran: combine those edits with
    // the merged map, against what this device had when the merge started.
    base_override = merge.local_path;
    reconcile(current);
    return;
  }
  QString commit_error;
  if (!commitWorkingCopy(path, QFileInfo(path).size(), &commit_error)) {
    setState(State::ActionRequired,
             commit_error.isEmpty()
                 ? tr("The combined map is on Map Studio, but Mapper could not "
                      "open it here. Reopen the map.")
                 : commit_error);
    return;
  }
  adoptRemoteRecord(current);
  workspace.file_size_bytes = QFileInfo(path).size();
  workspace.last_synced_at = QDateTime::currentDateTimeUtc();
  workspace.sync_problem.clear();
  saveWorkspace();
  base_override.clear();
  staged_path = path;
  staged_sha256 = current.value(QStringLiteral("sha256")).toString().toLower();
  removeStaleSnapshots();
  setState(State::Synced,
           tr("Combined your edits with those from %1").arg(merge.device));
  if (working_copy_reloader)
    working_copy_reloader(path);
}

void MapHubSyncController::stopForDivergence(const QString &reason) {
  stopped_for_conflict = true;
  workspace.sync_problem = QStringLiteral("newer_file_available");
  saveWorkspace();
  auto message =
      tr("This device and another device both changed the map. Both versions "
         "are safe. Choose Continue updating in Map Studio to pick one.");
  if (!reason.isEmpty())
    message = reason + QLatin1Char(' ') + message;
  setState(State::UpstreamChanged, message);
  emit upstreamChangeDetected(message);
}

bool MapHubSyncController::hasUnsentEdits(QString *local_sha) const {
  if (local_sha)
    local_sha->clear();
  if (revision_provider && revision_provider() != staged_revision)
    return true;
  QString error;
  const auto sha =
      MapHubApiClient::sha256ForFile(workspace.local_map_path, &error).toLower();
  if (local_sha)
    *local_sha = sha;
  return workspace.file_version_id.isEmpty() || sha.isEmpty() ||
         sha != workspace.file_sha256;
}

void MapHubSyncController::removeStaleSnapshots() {
  // Keep what the open file holds and the version last exchanged with
  // Map Studio, which is the base for merging another device's edits.
  const QDir directory(handoffDirectory());
  const auto keep_staged = QFileInfo(staged_path).fileName();
  const auto keep_base = QFileInfo(baseSnapshotPath()).fileName();
  for (const auto &name :
       directory.entryList({QStringLiteral("snapshot-*.omap")}, QDir::Files)) {
    if (name != keep_staged && name != keep_base)
      QFile::remove(directory.filePath(name));
  }
}

bool MapHubSyncController::checkpointFileVersion(QString *version_id) {
  if (upload_pending || stopped_for_conflict ||
      workspace.file_version_id.isEmpty())
    return false;
  QString error;
  const auto local_sha =
      MapHubApiClient::sha256ForFile(workspace.local_map_path, &error)
          .toLower();
  if (local_sha.isEmpty() || local_sha != workspace.file_sha256)
    return false;
  if (version_id)
    *version_id = workspace.file_version_id;
  return true;
}

void MapHubSyncController::setState(State state, const QString &text) {
  if (current_state == state && state_text == text)
    return;
  current_state = state;
  state_text = text;
  emit stateChanged(state, text);
}

bool MapHubSyncController::editable() const {
  return workspace.isValid() &&
         workspace.status != QLatin1String("submitted") &&
         workspace.status != QLatin1String("complete") &&
         workspace.status != QLatin1String("cancelled");
}

bool MapHubSyncController::saveWorkspace() {
  QString error;
  if (ManagedMapWorkspace::save(workspace, &error))
    return true;
  setState(
      State::ActionRequired,
      error.isEmpty()
          ? tr("Your map is safe, but its Map Studio status could not be saved.")
          : error);
  return false;
}

bool MapHubSyncController::commitWorkingCopy(const QString &snapshot_path,
                                             qint64 expected_size,
                                             QString *error) {
  if (error)
    error->clear();
  if (working_copy_committer)
    return working_copy_committer(snapshot_path, expected_size, error);
  const auto committed = copyFileAtomically(
      snapshot_path, workspace.local_map_path, expected_size);
  if (!committed && error)
    *error = tr("Your map is safe, but Mapper could not finish saving the open .omap file.");
  return committed;
}

} // namespace OpenOrienteering
