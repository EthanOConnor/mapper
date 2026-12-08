/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#include "map_hub_api_client.h"

#include <memory>

#include <QBuffer>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QHttpMultiPart>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStringList>
#include <QUrlQuery>
#include <QUuid>

#include "collaboration/zstd_codec.h"

namespace OpenOrienteering {

namespace {

constexpr qint64 max_json_response_bytes = 16LL * 1024 * 1024;
constexpr qint64 max_artifact_bytes = 2LL * 1024 * 1024 * 1024;

int effectivePort(const QUrl &url) {
  return url.port(url.scheme() == QLatin1String("https") ? 443 : 80);
}

QHttpPart textPart(const QByteArray &name, const QString &value) {
  QHttpPart part;
  part.setHeader(
      QNetworkRequest::ContentDispositionHeader,
      QStringLiteral("form-data; name=\"%1\"").arg(QString::fromLatin1(name)));
  part.setBody(value.toUtf8());
  return part;
}

bool validStableId(const QString &id) { return !QUuid(id).isNull(); }

MapHubApiClient::Error invalidIdentifierError() {
  return {0, QStringLiteral("invalid_identifier"),
          MapHubApiClient::tr(
              "Map Studio returned an invalid identifier; no request was "
              "sent.")};
}

bool decodeJsonResponse(QNetworkReply *reply, QByteArray *body,
                        MapHubApiClient::Error *error) {
  if (reply->rawHeader("Content-Encoding")
          .compare("zstd", Qt::CaseInsensitive) != 0)
    return true;

  QString decompression_error;
  auto decoded = ZstdCodec::decompress(*body, max_json_response_bytes,
                                       &decompression_error);
  if (decoded.isEmpty() && !body->isEmpty()) {
    *error = {
        reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(),
        QStringLiteral("invalid_compressed_response"), decompression_error};
    return false;
  }
  *body = std::move(decoded);
  return true;
}

struct ArtifactDownloadState {
  QCryptographicHash hash{QCryptographicHash::Sha256};
  qint64 received = 0;
  MapHubApiClient::Error error;
};

void consumeArtifactData(QNetworkReply *reply, QSaveFile *file,
                         ArtifactDownloadState *state, bool may_abort) {
  if (state->error)
    return;
  const auto data = reply->readAll();
  if (data.size() > max_artifact_bytes - state->received) {
    state->error = {
        reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(),
        QStringLiteral("response_too_large"),
        MapHubApiClient::tr(
            "The map artifact exceeds Mapper's 2 GiB download limit.")};
  } else {
    state->received += data.size();
    state->hash.addData(data);
    if (file->write(data) != data.size()) {
      auto message = file->errorString();
      if (message.isEmpty())
        message = MapHubApiClient::tr(
            "Mapper could not write the complete downloaded map.");
      state->error = {0, QStringLiteral("local_file"), message};
    }
  }
  if (state->error && may_abort)
    reply->abort();
}

} // namespace

MapHubApiClient::MapHubApiClient(QString server_url, QString bearer_token,
                                 QObject *parent)
    : QObject(parent),
      server_url(
          QUrl::fromUserInput(server_url).adjusted(QUrl::StripTrailingSlash)),
      bearer_token(std::move(bearer_token)),
      network(new QNetworkAccessManager(this)) {}

bool MapHubApiClient::isAcceptableServerUrl(const QUrl &url) {
  if (!url.isValid() || url.host().isEmpty() || !url.userInfo().isEmpty())
    return false;
  if ((!url.path().isEmpty() && url.path() != QLatin1String("/")) ||
      !url.query().isEmpty() || !url.fragment().isEmpty())
    return false;
  if (url.scheme() == QLatin1String("https"))
    return true;
  return url.scheme() == QLatin1String("http") &&
         (url.host() == QLatin1String("localhost") ||
          url.host() == QLatin1String("127.0.0.1") ||
          url.host() == QLatin1String("::1"));
}

bool MapHubApiClient::isConfigured() const {
  return isAcceptableServerUrl(server_url) && !bearer_token.trimmed().isEmpty();
}

QString MapHubApiClient::configurationError() const {
  if (!isAcceptableServerUrl(server_url))
    return tr("Map Studio requires an HTTPS server URL (HTTP is allowed only for "
              "localhost development).");
  if (bearer_token.trimmed().isEmpty())
    return tr("No Map Studio account token is stored for this server.");
  return {};
}

bool MapHubApiClient::isSameOrigin(const QUrl &url) const {
  return url.scheme().compare(server_url.scheme(), Qt::CaseInsensitive) == 0 &&
         url.host().compare(server_url.host(), Qt::CaseInsensitive) == 0 &&
         effectivePort(url) == effectivePort(server_url) &&
         url.userInfo().isEmpty();
}

QNetworkRequest MapHubApiClient::request(const QString &relative_path,
                                         bool authenticated) const {
  auto base = server_url;
  auto path = relative_path;
  if (!path.startsWith(QLatin1Char('/')))
    path.prepend(QLatin1Char('/'));
  base.setPath(path);
  base.setQuery(QString{});
  base.setFragment(QString{});
  return request(base, authenticated);
}

QNetworkRequest MapHubApiClient::request(const QUrl &url,
                                         bool authenticated) const {
  QNetworkRequest req(url);
  req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                   QNetworkRequest::SameOriginRedirectPolicy);
  req.setTransferTimeout(120000);
  req.setRawHeader("Accept", "application/json");
  req.setRawHeader("Accept-Encoding", "zstd");
  req.setRawHeader("User-Agent", "OpenOrienteering-Mapper/MapStudio-v2");
  if (authenticated && isSameOrigin(url))
    req.setRawHeader("Authorization",
                     QByteArray("Bearer ") + bearer_token.toUtf8());
  return req;
}

MapHubApiClient::Error MapHubApiClient::replyError(QNetworkReply *reply,
                                                   const QByteArray &body) {
  Error error;
  error.http_status =
      reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
  QJsonParseError parse_error;
  auto document = QJsonDocument::fromJson(body, &parse_error);
  if (parse_error.error == QJsonParseError::NoError) {
    auto object = document.object().value(QStringLiteral("error")).toObject();
    error.code = object.value(QStringLiteral("code")).toString();
    error.message = object.value(QStringLiteral("message")).toString();
  }
  if (error.message.isEmpty())
    error.message = reply->errorString();
  if (error.code.isEmpty()) {
    switch (reply->error()) {
    case QNetworkReply::OperationCanceledError:
      error.code = QStringLiteral("cancelled");
      break;
    case QNetworkReply::TimeoutError:
      error.code = QStringLiteral("timeout");
      break;
    default:
      error.code = QStringLiteral("network_error");
      break;
    }
  }
  return error;
}

void MapHubApiClient::finishJson(QNetworkReply *reply, JsonHandler handler) {
  finishJsonWithEtag(
      reply, [handler = std::move(handler)](
                 const QJsonObject &object, const QString &,
                 const Error &error) mutable { handler(object, error); });
}

void MapHubApiClient::finishJsonWithEtag(QNetworkReply *reply,
                                         JsonEtagHandler handler) {
  auto body = std::make_shared<QByteArray>();
  auto too_large = std::make_shared<bool>(false);
  reply->setReadBufferSize(max_json_response_bytes + 1);
  connect(reply, &QIODevice::readyRead, this, [reply, body, too_large] {
    if (*too_large)
      return;
    body->append(reply->readAll());
    if (body->size() > max_json_response_bytes) {
      *too_large = true;
      reply->abort();
    }
  });
  connect(
      reply, &QNetworkReply::finished, this,
      [reply, body, too_large, handler = std::move(handler)]() mutable {
        const auto response_etag = QString::fromUtf8(reply->rawHeader("ETag"));
        if (!*too_large) {
          body->append(reply->readAll());
          *too_large = body->size() > max_json_response_bytes;
        }
        if (*too_large) {
          handler({}, response_etag,
                  {reply->attribute(QNetworkRequest::HttpStatusCodeAttribute)
                       .toInt(),
                   QStringLiteral("response_too_large"),
                   MapHubApiClient::tr(
                       "Map Studio returned more than 16 MiB of JSON; Mapper "
                       "discarded the response.")});
          reply->deleteLater();
          return;
        }
        MapHubApiClient::Error decoding_error;
        if (!decodeJsonResponse(reply, body.get(), &decoding_error)) {
          handler({}, response_etag, decoding_error);
          reply->deleteLater();
          return;
        }
        if (reply->error() != QNetworkReply::NoError) {
          handler({}, response_etag, replyError(reply, *body));
          reply->deleteLater();
          return;
        }
        QJsonParseError parse_error;
        auto document = QJsonDocument::fromJson(*body, &parse_error);
        if (parse_error.error != QJsonParseError::NoError ||
            !document.isObject()) {
          handler({}, response_etag,
                  {reply->attribute(QNetworkRequest::HttpStatusCodeAttribute)
                       .toInt(),
                   QStringLiteral("invalid_response"),
                   MapHubApiClient::tr(
                       "Map Studio returned an invalid JSON response.")});
        } else {
          handler(document.object(), response_etag, {});
        }
        reply->deleteLater();
      });
}

void MapHubApiClient::sendJson(const QByteArray &method,
                               const QString &relative_path,
                               const QJsonObject &body, bool authenticated,
                               JsonHandler handler) {
  if (!ensureReady(authenticated, handler))
    return;
  auto req = request(relative_path, authenticated);
  req.setHeader(QNetworkRequest::ContentTypeHeader,
                QStringLiteral("application/json"));
  auto data = QJsonDocument(body).toJson(QJsonDocument::Compact);
  auto *reply = network->sendCustomRequest(req, method, data);
  finishJson(reply, std::move(handler));
}

bool MapHubApiClient::ensureReady(bool authenticated,
                                  const JsonHandler &handler) const {
  if (!isAcceptableServerUrl(server_url)) {
    handler({}, {0, QStringLiteral("invalid_configuration"),
                 tr("Map Studio requires an HTTPS server URL (HTTP is allowed "
                    "only for localhost development).")});
    return false;
  }
  if (authenticated && bearer_token.trimmed().isEmpty()) {
    handler({}, {0, QStringLiteral("invalid_configuration"),
                 tr("No Map Studio account token is stored for this "
                    "server.")});
    return false;
  }
  return true;
}

void MapHubApiClient::conditionalGet(const QString &relative_path,
                                     const QString &query,
                                     const QString &etag,
                                     SyncStateHandler handler) {
  if (!ensureReady(true, [handler](const QJsonObject &, const Error &error) {
        handler({}, {}, false, error);
      }))
    return;
  auto req = request(relative_path);
  if (!query.isEmpty()) {
    auto url = req.url();
    url.setQuery(query);
    req.setUrl(url);
  }
  if (!etag.isEmpty())
    req.setRawHeader("If-None-Match", etag.toUtf8());
  auto *reply = network->get(req);
  auto body = std::make_shared<QByteArray>();
  connect(reply, &QNetworkReply::readyRead, this,
          [reply, body] { body->append(reply->readAll()); });
  connect(
      reply, &QNetworkReply::finished, this,
      [reply, body, handler = std::move(handler)]() mutable {
        body->append(reply->readAll());
        const auto status =
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto response_etag = QString::fromUtf8(reply->rawHeader("ETag"));
        MapHubApiClient::Error decoding_error;
        if (status == 304) {
          handler({}, response_etag, true, {});
        } else if (!decodeJsonResponse(reply, body.get(), &decoding_error)) {
          handler({}, response_etag, false, decoding_error);
        } else if (reply->error() != QNetworkReply::NoError) {
          handler({}, response_etag, false, replyError(reply, *body));
        } else {
          QJsonParseError parse_error;
          const auto document = QJsonDocument::fromJson(*body, &parse_error);
          if (parse_error.error != QJsonParseError::NoError ||
              !document.isObject())
            handler({}, response_etag, false,
                    {status, QStringLiteral("invalid_response"),
                     tr("Map Studio returned an invalid JSON response.")});
          else
            handler(document.object(), response_etag, false, {});
        }
        reply->deleteLater();
      });
}

void MapHubApiClient::health(JsonHandler handler) {
  if (!ensureReady(false, handler))
    return;
  finishJson(network->get(request(QStringLiteral("/api/v2/health"), false)),
             std::move(handler));
}

void MapHubApiClient::beginDeviceConnection(const QString &client_name,
                                            JsonHandler handler) {
  auto name = client_name.trimmed();
  if (name.isEmpty() || name.size() > 80) {
    handler({}, {0, QStringLiteral("invalid_client_name"),
                 tr("Mapper could not create a valid name for this device.")});
    return;
  }
  sendJson("POST", QStringLiteral("/api/v2/auth/device/connect"),
           {{QStringLiteral("client_name"), name}}, false, std::move(handler));
}

void MapHubApiClient::exchangeDeviceConnection(const QString &request_id,
                                               const QString &device_secret,
                                               JsonHandler handler) {
  if (!validStableId(request_id)) {
    handler({}, invalidIdentifierError());
    return;
  }
  if (device_secret.isEmpty() || device_secret.size() > 200) {
    handler({}, {0, QStringLiteral("invalid_connection_secret"),
                 tr("The Map Studio connection request is invalid.")});
    return;
  }
  sendJson(
      "POST",
      QStringLiteral("/api/v2/auth/device/connect/%1/exchange").arg(request_id),
      {{QStringLiteral("device_secret"), device_secret}}, false,
      std::move(handler));
}

void MapHubApiClient::me(JsonHandler handler) {
  if (!ensureReady(true, handler))
    return;
  finishJson(network->get(request(QStringLiteral("/api/v2/me"))),
             std::move(handler));
}

void MapHubApiClient::maps(JsonHandler handler) {
  if (!ensureReady(true, handler))
    return;
  finishJson(network->get(request(QStringLiteral("/api/v2/maps"))),
             std::move(handler));
}

void MapHubApiClient::mapDetails(const QString &map_id, JsonHandler handler) {
  if (!ensureReady(true, handler))
    return;
  if (!validStableId(map_id)) {
    handler({}, invalidIdentifierError());
    return;
  }
  finishJson(
      network->get(request(QStringLiteral("/api/v2/maps/%1").arg(map_id))),
      std::move(handler));
}

void MapHubApiClient::createMap(const QJsonObject &map,
                                const QString &idempotency_key,
                                JsonHandler handler) {
  if (!ensureReady(true, handler))
    return;
  if (!validStableId(idempotency_key)) {
    handler({}, invalidIdentifierError());
    return;
  }
  auto req = request(QStringLiteral("/api/v2/maps"));
  req.setHeader(QNetworkRequest::ContentTypeHeader,
                QStringLiteral("application/json"));
  req.setRawHeader("Idempotency-Key", idempotency_key.toUtf8());
  finishJson(network->post(req, QJsonDocument(map).toJson(
                                    QJsonDocument::Compact)),
             std::move(handler));
}

void MapHubApiClient::claimMap(const QString &map_id, JsonHandler handler) {
  if (!validStableId(map_id)) {
    handler({}, invalidIdentifierError());
    return;
  }
  sendJson("POST", QStringLiteral("/api/v2/maps/%1/claim").arg(map_id), {},
           true, std::move(handler));
}

void MapHubApiClient::releaseClaim(const QString &map_id, bool discard,
                                   JsonHandler handler) {
  if (!ensureReady(true, handler))
    return;
  if (!validStableId(map_id)) {
    handler({}, invalidIdentifierError());
    return;
  }
  auto req = request(QStringLiteral("/api/v2/maps/%1/claim").arg(map_id));
  if (discard) {
    auto url = req.url();
    url.setQuery(QStringLiteral("discard=1"));
    req.setUrl(url);
  }
  finishJson(network->deleteResource(req), std::move(handler));
}

void MapHubApiClient::workingFile(const QString &map_id, const QString &etag,
                                  SyncStateHandler handler) {
  if (!validStableId(map_id)) {
    handler({}, {}, false, invalidIdentifierError());
    return;
  }
  conditionalGet(QStringLiteral("/api/v2/maps/%1/working-file").arg(map_id),
                 {}, etag, std::move(handler));
}

void MapHubApiClient::uploadWorkingFile(
    const QString &map_id, const QString &file_path,
    const QString &base_version_id, const QString &base_revision_id,
    const QString &file_sha256, const QString &device_name,
    const QString &idempotency_key, JsonHandler handler) {
  if (!ensureReady(true, handler))
    return;
  static const QRegularExpression hash_pattern(
      QStringLiteral("^[0-9a-f]{64}$"));
  if (!validStableId(map_id) ||
      (!base_version_id.isEmpty() && !validStableId(base_version_id)) ||
      (!base_revision_id.isEmpty() && !validStableId(base_revision_id)) ||
      !hash_pattern.match(file_sha256).hasMatch() ||
      !validStableId(idempotency_key)) {
    handler({}, {0, QStringLiteral("invalid_request_metadata"),
                 tr("The saved-map upload metadata is invalid.")});
    return;
  }
  auto req =
      request(QStringLiteral("/api/v2/maps/%1/working-file").arg(map_id));
  req.setRawHeader("Idempotency-Key", idempotency_key.toUtf8());
  auto *multi = new QHttpMultiPart(QHttpMultiPart::FormDataType);
  multi->append(textPart("base_version_id", base_version_id));
  multi->append(textPart("base_revision_id", base_revision_id));
  multi->append(textPart("sha256", file_sha256));
  multi->append(textPart("device_name", device_name.left(80)));
  QHttpPart file_part;
  file_part.setHeader(
      QNetworkRequest::ContentDispositionHeader,
      QStringLiteral("form-data; name=\"file\"; filename=\"map.omap\""));
  file_part.setHeader(QNetworkRequest::ContentTypeHeader,
                      QStringLiteral("application/vnd.openorienteering.omap"));
  auto *file = new QFile(file_path, multi);
  if (!file->open(QIODevice::ReadOnly) || file->size() > max_artifact_bytes) {
    const auto message =
        file->isOpen() ? tr("The map exceeds the 2 GiB upload limit.")
                       : file->errorString();
    delete multi;
    handler({}, {0, QStringLiteral("local_file"), message});
    return;
  }
  file_part.setBodyDevice(file);
  multi->append(file_part);
  auto *reply = network->post(req, multi);
  multi->setParent(reply);
  finishJson(reply, std::move(handler));
}

void MapHubApiClient::publish(const QString &map_id,
                              const QString &working_file_id,
                              const QString &label, const QString &summary,
                              bool release_claim,
                              const QString &idempotency_key,
                              JsonHandler handler) {
  if (!ensureReady(true, handler))
    return;
  if (!validStableId(map_id) || !validStableId(working_file_id) ||
      !validStableId(idempotency_key)) {
    handler({}, invalidIdentifierError());
    return;
  }
  auto req = request(QStringLiteral("/api/v2/maps/%1/publish").arg(map_id));
  req.setHeader(QNetworkRequest::ContentTypeHeader,
                QStringLiteral("application/json"));
  req.setRawHeader("Idempotency-Key", idempotency_key.toUtf8());
  QJsonObject body{{QStringLiteral("working_file_id"), working_file_id},
                   {QStringLiteral("release_claim"), release_claim}};
  if (!label.trimmed().isEmpty())
    body.insert(QStringLiteral("label"), label.trimmed().left(120));
  if (!summary.trimmed().isEmpty())
    body.insert(QStringLiteral("summary"), summary.trimmed().left(4000));
  finishJson(
      network->post(req, QJsonDocument(body).toJson(QJsonDocument::Compact)),
      std::move(handler));
}

void MapHubApiClient::templates(const QString &map_id, const QString &etag,
                                SyncStateHandler handler, bool include_vector) {
  if (!map_id.isEmpty() && !validStableId(map_id)) {
    handler({}, {}, false, invalidIdentifierError());
    return;
  }
  QStringList query;
  if (!map_id.isEmpty())
    query.push_back(QStringLiteral("map_id=%1").arg(map_id));
  if (include_vector)
    query.push_back(QStringLiteral("include=vector"));
  conditionalGet(QStringLiteral("/api/v2/templates"),
                 query.join(QLatin1Char('&')), etag, std::move(handler));
}

void MapHubApiClient::uploadFieldAsset(
    const QString &map_id, const QString &file_path, const QString &sha256,
    qint64 size_bytes, const QString &purpose, const QDateTime &recorded_start,
    const QDateTime &recorded_end, const QJsonObject &device,
    const QString &original_name, const QString &idempotency_key,
    JsonHandler handler) {
  if (!ensureReady(true, handler))
    return;
  constexpr qint64 max_field_asset_bytes = 64LL * 1024 * 1024;
  static const QRegularExpression hash_pattern(
      QStringLiteral("^[0-9a-f]{64}$"));
  if (!validStableId(map_id) || !hash_pattern.match(sha256).hasMatch() ||
      size_bytes < 1 || size_bytes > max_field_asset_bytes ||
      !validStableId(idempotency_key)) {
    handler({}, {0, QStringLiteral("invalid_request_metadata"),
                 tr("The field-asset upload metadata is invalid.")});
    return;
  }
  auto req =
      request(QStringLiteral("/api/v2/maps/%1/field-assets").arg(map_id));
  req.setRawHeader("Idempotency-Key", idempotency_key.toUtf8());
  auto *multi = new QHttpMultiPart(QHttpMultiPart::FormDataType);
  multi->append(textPart("sha256", sha256));
  multi->append(textPart("size_bytes", QString::number(size_bytes)));
  multi->append(textPart("purpose", purpose.isEmpty()
                                        ? QStringLiteral("field_check")
                                        : purpose));
  if (recorded_start.isValid())
    multi->append(textPart(
        "recorded_start",
        recorded_start.toUTC().toString(Qt::ISODateWithMs)));
  if (recorded_end.isValid())
    multi->append(textPart(
        "recorded_end", recorded_end.toUTC().toString(Qt::ISODateWithMs)));
  if (!device.isEmpty())
    multi->append(textPart("device",
                           QString::fromUtf8(QJsonDocument(device).toJson(
                               QJsonDocument::Compact))));
  // The declared original name may contain anything; the file-part name
  // must stay a safe header token.
  auto filename = original_name;
  filename.remove(QLatin1Char('"'));
  filename.remove(QLatin1Char('\\'));
  filename.remove(QLatin1Char('\r'));
  filename.remove(QLatin1Char('\n'));
  if (filename.isEmpty())
    filename = QStringLiteral("tracklog.gpx");
  if (!original_name.isEmpty())
    multi->append(textPart("original_name", original_name));
  QHttpPart file_part;
  file_part.setHeader(
      QNetworkRequest::ContentDispositionHeader,
      QStringLiteral("form-data; name=\"file\"; filename=\"%1\"")
          .arg(filename));
  file_part.setHeader(QNetworkRequest::ContentTypeHeader,
                      QStringLiteral("application/gpx+xml"));
  auto *file = new QFile(file_path, multi);
  if (!file->open(QIODevice::ReadOnly) || file->size() != size_bytes) {
    const auto message =
        file->isOpen()
            ? tr("The tracklog changed while its upload was prepared.")
            : file->errorString();
    delete multi;
    handler({}, {0, QStringLiteral("local_file"), message});
    return;
  }
  file_part.setBodyDevice(file);
  multi->append(file_part);
  auto *reply = network->post(req, multi);
  multi->setParent(reply);
  finishJson(reply, std::move(handler));
}

void MapHubApiClient::listFieldAssets(const QString &map_id,
                                      JsonHandler handler) {
  if (!ensureReady(true, handler))
    return;
  if (!validStableId(map_id)) {
    handler({}, invalidIdentifierError());
    return;
  }
  finishJson(network->get(request(
                 QStringLiteral("/api/v2/maps/%1/field-assets").arg(map_id))),
             std::move(handler));
}

QString MapHubApiClient::sha256ForFile(const QString &path, QString *error) {
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly)) {
    if (error)
      *error = file.errorString();
    return {};
  }
  QCryptographicHash hash(QCryptographicHash::Sha256);
  if (!hash.addData(&file)) {
    if (error)
      *error = file.errorString();
    return {};
  }
  return QString::fromLatin1(hash.result().toHex());
}

void MapHubApiClient::downloadArtifact(const QUrl &url,
                                       const QString &expected_sha256,
                                       const QString &destination,
                                       DownloadHandler handler) {
  downloadArtifact(url, expected_sha256, -1, destination, std::move(handler));
}

void MapHubApiClient::downloadArtifact(const QUrl &url,
                                       const QString &expected_sha256,
                                       qint64 expected_size,
                                       const QString &destination,
                                       DownloadHandler handler) {
  if (!isAcceptableServerUrl(server_url) || bearer_token.trimmed().isEmpty()) {
    handler({},
            {0, QStringLiteral("invalid_configuration"), configurationError()});
    return;
  }
  static const QRegularExpression sha256_pattern(
      QStringLiteral("^[0-9a-fA-F]{64}$"));
  if (!sha256_pattern.match(expected_sha256).hasMatch()) {
    handler({}, {0, QStringLiteral("invalid_checksum"),
                 tr("Map Studio did not provide a valid SHA-256 checksum for "
                    "this artifact; it was not downloaded.")});
    return;
  }
  if (expected_size > max_artifact_bytes) {
    handler({}, {0, QStringLiteral("response_too_large"),
                 tr("The map artifact exceeds Mapper's 2 GiB download "
                    "limit.")});
    return;
  }
  if (!isSameOrigin(url)) {
    handler({}, {0, QStringLiteral("untrusted_download"),
                 tr("Map Studio returned an artifact URL on a different origin; "
                    "the token was not sent.")});
    return;
  }
  auto download_request = request(url);
  download_request.setRawHeader("Accept", "application/octet-stream");
  download_request.setRawHeader("Accept-Encoding", "identity");
  auto *reply = network->get(download_request);
  auto *file = new QSaveFile(destination, reply);
  if (!file->open(QIODevice::WriteOnly)) {
    auto message = file->errorString();
    reply->abort();
    reply->deleteLater();
    handler({}, {0, QStringLiteral("local_file"), message});
    return;
  }
  auto *state = new ArtifactDownloadState;
  connect(reply, &QNetworkReply::downloadProgress, this,
          &MapHubApiClient::downloadProgress);
  connect(
      reply, &QNetworkReply::metaDataChanged, this,
      [reply, state, expected_size] {
        bool valid = false;
        const auto length = reply->header(QNetworkRequest::ContentLengthHeader)
                                .toLongLong(&valid);
        if (valid &&
            (length > max_artifact_bytes ||
             (expected_size >= 0 && length != expected_size)) &&
            !state->error) {
          state->error = {
              reply->attribute(QNetworkRequest::HttpStatusCodeAttribute)
                  .toInt(),
              length > max_artifact_bytes ? QStringLiteral("response_too_large")
                                          : QStringLiteral("size_mismatch"),
              length > max_artifact_bytes
                  ? MapHubApiClient::tr("The map artifact exceeds Mapper's 2 "
                                        "GiB download limit.")
                  : MapHubApiClient::tr(
                        "The map artifact response size did not match its "
                        "revision metadata.")};
          reply->abort();
        }
      });
  connect(reply, &QIODevice::readyRead, this, [reply, file, state] {
    consumeArtifactData(reply, file, state, true);
  });
  connect(
      reply, &QNetworkReply::finished, this,
      [reply, file, state, destination, expected_sha256, expected_size,
       handler = std::move(handler)]() mutable {
        consumeArtifactData(reply, file, state, false);
        const auto actual = QString::fromLatin1(state->hash.result().toHex());
        const auto received = state->received;
        const auto state_error = state->error;
        bool header_size_valid = false;
        const auto header_size =
            reply->rawHeader("X-Artifact-Size").toLongLong(&header_size_valid);
        const auto header_sha =
            QString::fromLatin1(reply->rawHeader("X-Artifact-SHA256"));
        delete state;
        if (state_error) {
          file->cancelWriting();
          handler({}, state_error);
        } else if (reply->error() != QNetworkReply::NoError) {
          file->cancelWriting();
          handler({}, replyError(reply, {}));
        } else if (expected_size >= 0 &&
                   (!header_size_valid || header_size != expected_size ||
                    header_sha.compare(expected_sha256, Qt::CaseInsensitive) !=
                        0)) {
          file->cancelWriting();
          handler({},
                  {reply->attribute(QNetworkRequest::HttpStatusCodeAttribute)
                       .toInt(),
                   QStringLiteral("artifact_metadata_mismatch"),
                   MapHubApiClient::tr(
                       "Map Studio did not bind the download response to the "
                       "requested revision metadata.")});
        } else if (actual.compare(expected_sha256, Qt::CaseInsensitive) != 0) {
          file->cancelWriting();
          handler({},
                  {reply->attribute(QNetworkRequest::HttpStatusCodeAttribute)
                       .toInt(),
                   QStringLiteral("checksum_mismatch"),
                   MapHubApiClient::tr("The downloaded map did not match the "
                                       "server checksum; it was not opened.")});
        } else if (expected_size >= 0 && received != expected_size) {
          file->cancelWriting();
          handler({},
                  {reply->attribute(QNetworkRequest::HttpStatusCodeAttribute)
                       .toInt(),
                   QStringLiteral("size_mismatch"),
                   MapHubApiClient::tr(
                       "The downloaded map size did not match the revision "
                       "metadata; it was not opened.")});
        } else if (!file->commit()) {
          handler({}, {0, QStringLiteral("local_file"), file->errorString()});
        } else {
          handler(destination, {});
        }
        reply->deleteLater();
      });
}

} // namespace OpenOrienteering
