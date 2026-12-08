/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#ifndef OPENORIENTEERING_MAP_HUB_API_CLIENT_H
#define OPENORIENTEERING_MAP_HUB_API_CLIENT_H

#include <functional>

#include <QDateTime>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QUrl>

class QNetworkAccessManager;
class QNetworkReply;
class QNetworkRequest;

namespace OpenOrienteering {

class MapHubApiClient : public QObject {
  Q_OBJECT
public:

  struct Error {
    int http_status = 0;
    QString code;
    QString message;

    explicit operator bool() const { return !message.isEmpty(); }
  };

  using JsonHandler = std::function<void(const QJsonObject &, const Error &)>;
  using JsonEtagHandler = std::function<void(
      const QJsonObject &, const QString &etag, const Error &)>;
  using DownloadHandler = std::function<void(const QString &, const Error &)>;
  using SyncStateHandler =
      std::function<void(const QJsonObject &, const QString &etag,
                         bool not_modified, const Error &)>;

  explicit MapHubApiClient(QString server_url, QString bearer_token,
                           QObject *parent = nullptr);

  const QUrl &serverUrl() const { return server_url; }
  bool isConfigured() const;
  QString configurationError() const;

  // Cascade Map Studio API v2. The contract is docs/mapper-api-v2.md in the
  // map-studio repository. Every id is a UUID; maps are addressed by id.

  /** GET /api/v2/health (no token). Identifies a Map Studio server. */
  void health(JsonHandler handler);
  /** Device sign-in: POST /api/v2/auth/device/connect (no token). */
  void beginDeviceConnection(const QString &client_name, JsonHandler handler);
  /** Device sign-in: POST /api/v2/auth/device/connect/{id}/exchange. */
  void exchangeDeviceConnection(const QString &request_id,
                                const QString &device_secret,
                                JsonHandler handler);
  /** GET /api/v2/me: the account and its capabilities; checks the token. */
  void me(JsonHandler handler);

  /** GET /api/v2/maps */
  void maps(JsonHandler handler);
  /** GET /api/v2/maps/{id}: map, revisions and templates. */
  void mapDetails(const QString &map_id, JsonHandler handler);
  /** POST /api/v2/maps */
  void createMap(const QJsonObject &map, const QString &idempotency_key,
                 JsonHandler handler);

  /** POST /api/v2/maps/{id}/claim: claim the map for updating, or resume. */
  void claimMap(const QString &map_id, JsonHandler handler);
  /** DELETE /api/v2/maps/{id}/claim, optionally discarding the working file. */
  void releaseClaim(const QString &map_id, bool discard, JsonHandler handler);

  /** GET /api/v2/maps/{id}/working-file, conditional on etag. */
  void workingFile(const QString &map_id, const QString &etag,
                   SyncStateHandler handler);
  /** POST /api/v2/maps/{id}/working-file: replace working-file version
   * base_version_id (empty for the first upload) with the file. */
  void uploadWorkingFile(const QString &map_id, const QString &file_path,
                         const QString &base_version_id,
                         const QString &base_revision_id,
                         const QString &file_sha256,
                         const QString &device_name,
                         const QString &idempotency_key, JsonHandler handler);
  /** POST /api/v2/maps/{id}/publish: a new current revision from the
   * working file. */
  void publish(const QString &map_id, const QString &working_file_id,
               const QString &label, const QString &summary,
               bool release_claim, const QString &idempotency_key,
               JsonHandler handler);

  /** GET /api/v2/templates[?map_id=]: tile layers for a map plus the
   * club-wide ones, or all of them when map_id is empty. With
   * include_vector, the listing also has FlatGeobuf vector templates
   * (G16b, `include=vector`); it has its own ETag. */
  void templates(const QString &map_id, const QString &etag,
                 SyncStateHandler handler, bool include_vector = false);

  void downloadArtifact(const QUrl &url, const QString &expected_sha256,
                        const QString &destination, DownloadHandler handler);
  void downloadArtifact(const QUrl &url, const QString &expected_sha256,
                        qint64 expected_size, const QString &destination,
                        DownloadHandler handler);
  /** POST /api/v2/maps/{id}/field-assets: uploads a GPX tracklog.
   * recorded_start/recorded_end and device are optional. */
  void uploadFieldAsset(const QString &map_id, const QString &file_path,
                        const QString &sha256, qint64 size_bytes,
                        const QString &purpose,
                        const QDateTime &recorded_start,
                        const QDateTime &recorded_end,
                        const QJsonObject &device,
                        const QString &original_name,
                        const QString &idempotency_key, JsonHandler handler);
  /** GET /api/v2/maps/{id}/field-assets */
  void listFieldAssets(const QString &map_id, JsonHandler handler);

  static QString sha256ForFile(const QString &path, QString *error = nullptr);
  static bool isAcceptableServerUrl(const QUrl &url);

signals:
  void downloadProgress(qint64 received, qint64 total);

private:
  QNetworkRequest request(const QString &relative_path,
                          bool authenticated = true) const;
  QNetworkRequest request(const QUrl &url, bool authenticated = true) const;
  void finishJson(QNetworkReply *reply, JsonHandler handler);
  void finishJsonWithEtag(QNetworkReply *reply, JsonEtagHandler handler);
  void sendJson(const QByteArray &method, const QString &relative_path,
                const QJsonObject &body, bool authenticated,
                JsonHandler handler);
  bool ensureReady(bool authenticated, const JsonHandler &handler) const;
  void conditionalGet(const QString &relative_path, const QString &query,
                      const QString &etag, SyncStateHandler handler);
  bool isSameOrigin(const QUrl &url) const;
  static Error replyError(QNetworkReply *reply, const QByteArray &body);

  QUrl server_url;
  QString bearer_token;
  QNetworkAccessManager *network;
};

} // namespace OpenOrienteering

#endif
