/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#include "map_hub_workspace_t.h"

#include <algorithm>
#include <cerrno>
#include <limits>
#include <memory>
#include <utility>

#include <zstd.h>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>
#include <QtTest>

#include "collaboration/field_asset_store.h"
#include "collaboration/managed_map_workspace.h"
#include "collaboration/map_hub_api_client.h"
#include "collaboration/map_hub_credentials.h"
#include "collaboration/map_hub_device_authorization.h"
#include "collaboration/map_hub_imagery_catalog.h"
#include "collaboration/map_hub_read_only_document.h"
#include "collaboration/map_hub_sync_queue.h"
#include "collaboration/map_hub_workspace.h"
#include "collaboration/oom_json.h"
#include "collaboration/zstd_codec.h"
#include "imagery/imagery_catalog_repository.h"
#include "imagery/oic_catalog.h"
#include "imagery/tile_network_manager.h"

using namespace OpenOrienteering;

namespace {

class DeviceAuthorizationServer final : public QObject {
public:
  DeviceAuthorizationServer() {
    connect(&server, &QTcpServer::newConnection, this, [this] {
      while (auto *socket = server.nextPendingConnection()) {
        connect(socket, &QTcpSocket::readyRead, socket,
                [this, socket] { handle(socket); });
      }
    });
  }

  bool start() { return server.listen(QHostAddress::LocalHost); }
  QString url() const {
    return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
  }
  int requestCount() const { return request_count; }
  bool valid() const { return error.isEmpty(); }
  QString failure() const { return error; }
  QString errorString() const { return server.errorString(); }

private:
  void handle(QTcpSocket *socket) {
    auto request = socket->readAll();
    if (!request.contains("\r\n\r\n"))
      return;
    const auto request_line = request.left(request.indexOf("\r\n"));
    QByteArray payload;
    if (request_count == 0) {
      if (!request_line.startsWith("POST /api/v2/auth/device/connect HTTP/1.1"))
        error = QStringLiteral("unexpected start request");
      payload =
          QStringLiteral(
              R"({"request_id":"11111111-1111-1111-1111-111111111111","device_secret":"a-connection-secret","user_code":"123456","verification_url":"%1/account/mapper/connect/11111111-1111-1111-1111-111111111111/","expires_in":10,"interval":1})")
              .arg(url())
              .toUtf8();
      respond(socket, "201 Created", payload);
    } else if (request_count == 1) {
      if (!request_line.startsWith(
              "POST "
              "/api/v2/auth/device/connect/"
              "11111111-1111-1111-1111-111111111111/exchange HTTP/1.1"))
        error = QStringLiteral("unexpected exchange request");
      respond(socket, "202 Accepted",
              QByteArrayLiteral(R"({"status":"pending"})"));
    } else if (request_count == 2) {
      respond(
          socket, "201 Created",
          QByteArrayLiteral(
              R"({"status":"connected","token":"cocm_connected","user":{"id":"22222222-2222-4222-8222-222222222222","username":"ethan","display_name":"Ethan O'Connor","role":"admin"}})"));
    } else {
      error = QStringLiteral("unexpected extra connection request");
      respond(socket, "500 Internal Server Error", QByteArrayLiteral("{}"));
    }
    ++request_count;
  }

  static void respond(QTcpSocket *socket, const QByteArray &status,
                      const QByteArray &payload) {
    socket->write("HTTP/1.1 " + status +
                  "\r\nContent-Type: application/json\r\nContent-Length: " +
                  QByteArray::number(payload.size()) +
                  "\r\nConnection: close\r\n\r\n" + payload);
    socket->disconnectFromHost();
  }

  QTcpServer server;
  int request_count = 0;
  QString error;
};

} // namespace

void MapHubWorkspaceTest::canonicalizesOperationJsonExactly() {
  const QJsonObject value{
      {QStringLiteral("z"),
       QJsonArray{QString::fromUtf8("é\n"), QJsonValue::Null}},
      {QStringLiteral("a"),
       QJsonObject{{QStringLiteral("n"),
                    QJsonValue(std::numeric_limits<qint64>::max())},
                   {QStringLiteral("b"), true}}},
      {QStringLiteral("xml"),
       QStringLiteral(
           "<object uuid=\"00000000-0000-4000-8000-000000000001\"/>")}};
  QString error;
  const auto bytes = OomJson::canonical(value, &error);
  QVERIFY2(!bytes.isEmpty(), qPrintable(error));
  QCOMPARE(
      bytes,
      QByteArray(
          "{\"a\":{\"b\":true,\"n\":9223372036854775807},\"xml\":\"<object "
          "uuid=\\\"00000000-0000-4000-8000-000000000001\\\"/>\",\"z\":[\""
          "\xc3\xa9\\n\",null]}"));
}

void MapHubWorkspaceTest::rejectsValuesOutsideOperationJsonProfile() {
  QString error;
  QVERIFY(OomJson::canonical(QJsonValue(-1), &error).isEmpty());
  QVERIFY(!error.isEmpty());

  error.clear();
  QString lone_surrogate(1, QChar(0xd800));
  QVERIFY(OomJson::canonical(lone_surrogate, &error).isEmpty());
  QVERIFY(!error.isEmpty());

  error.clear();
  QVERIFY(OomJson::canonical(QJsonObject{{QString::fromUtf8("é"), 1}}, &error)
              .isEmpty());
  QVERIFY(!error.isEmpty());
}

void MapHubWorkspaceTest::boundsZstdTransportFrames() {
  const auto source = QByteArray("semantic-map-operation\n").repeated(4096);
  QString error;
  const auto frame = ZstdCodec::compress(source, 3, &error);
  QVERIFY2(!frame.isEmpty(), qPrintable(error));
  QVERIFY(frame.size() < source.size());
  QCOMPARE(ZstdCodec::decompress(frame, source.size(), &error), source);

  error.clear();
  QVERIFY(ZstdCodec::decompress(frame, source.size() - 1, &error).isEmpty());
  QVERIFY(!error.isEmpty());

  error.clear();
  QVERIFY(ZstdCodec::decompress(frame + frame, source.size() * 2, &error)
              .isEmpty());
  QVERIFY(!error.isEmpty());

  auto corrupt = frame;
  corrupt[0] ^= char(0x40);
  error.clear();
  QVERIFY(ZstdCodec::decompress(corrupt, source.size(), &error).isEmpty());
  QVERIFY(!error.isEmpty());
}

namespace {

// A streamed zstd frame without a content size, like the ones Cloudflare
// sends for HTTP responses, using the given window.
QByteArray streamedZstdFrame(const QByteArray &input, int window_log) {
  std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> context(
      ZSTD_createCCtx(), &ZSTD_freeCCtx);
  if (!context ||
      ZSTD_isError(ZSTD_CCtx_setParameter(context.get(), ZSTD_c_windowLog,
                                          window_log)) ||
      ZSTD_isError(ZSTD_CCtx_setParameter(context.get(),
                                          ZSTD_c_contentSizeFlag, 0)))
    return {};
  QByteArray output(qsizetype(ZSTD_compressBound(std::size_t(input.size()))) +
                        64,
                    Qt::Uninitialized);
  ZSTD_outBuffer out{output.data(), std::size_t(output.size()), 0};
  ZSTD_inBuffer in{input.constData(), std::size_t(input.size()), 0};
  // Feed the input before ending the frame, so the source size stays
  // unknown and the encoder keeps the requested window.
  if (ZSTD_isError(
          ZSTD_compressStream2(context.get(), &out, &in, ZSTD_e_continue)))
    return {};
  for (;;) {
    const auto remaining =
        ZSTD_compressStream2(context.get(), &out, &in, ZSTD_e_end);
    if (ZSTD_isError(remaining))
      return {};
    if (remaining == 0)
      break;
  }
  output.resize(qsizetype(out.pos));
  return output;
}

// The window log from a frame's Window_Descriptor (RFC 8878, 3.1.1.1.2);
// -1 for single-segment frames, which have none.
int frameWindowLog(const QByteArray &frame) {
  if (frame.size() < 6)
    return -1;
  const auto descriptor = quint8(frame[4]);
  if (descriptor & 0x20)
    return -1;
  return 10 + (quint8(frame[5]) >> 3);
}

} // namespace

void MapHubWorkspaceTest::capsStreamingZstdWindow() {
  // Responses re-encoded by Cloudflare carry no content size and a 2 MiB
  // window; the decoder must accept up to RFC 9659's 8 MiB and refuse more,
  // instead of allocating whatever a frame header asks for.
  const auto source = QByteArray("{\"operation\":\"move\"}\n").repeated(2048);
  for (auto const window_log : {21, 23}) {
    const auto frame = streamedZstdFrame(source, window_log);
    QVERIFY(!frame.isEmpty());
    QCOMPARE(frameWindowLog(frame), window_log);
    QCOMPARE(ZSTD_getFrameContentSize(frame.constData(),
                                      std::size_t(frame.size())),
             ZSTD_CONTENTSIZE_UNKNOWN);
    QString error;
    QCOMPARE(ZstdCodec::decompress(frame, source.size(), &error), source);
  }

  const auto oversized = streamedZstdFrame(source, 24);
  QVERIFY(!oversized.isEmpty());
  QCOMPARE(frameWindowLog(oversized), 24);
  QString error;
  QVERIFY(ZstdCodec::decompress(oversized, source.size(), &error).isEmpty());
  QVERIFY(!error.isEmpty());
}

void MapHubWorkspaceTest::workingFileStateDecodesBoundedZstd() {
  QTcpServer server;
  if (!server.listen(QHostAddress::LocalHost))
    QSKIP("The test sandbox does not permit a loopback listener");

  const auto map_id = QStringLiteral("60000000-0000-4000-8000-000000000081");
  const QByteArray json =
      "{\"working_file\":{\"id\":\"70000000-0000-4000-8000-000000000081\","
      "\"generation\":3}}";
  QString compression_error;
  const auto compressed = ZstdCodec::compress(json, 3, &compression_error);
  QVERIFY2(!compressed.isEmpty(), qPrintable(compression_error));

  QList<QByteArray> requests;
  connect(&server, &QTcpServer::newConnection, this, [&] {
    auto *socket = server.nextPendingConnection();
    connect(socket, &QTcpSocket::readyRead, this,
            [&, socket, bytes = QByteArray{}, responded = false]() mutable {
              if (responded)
                return;
              bytes.append(socket->readAll());
              if (!bytes.contains("\r\n\r\n"))
                return;
              responded = true;
              requests.push_back(bytes);
              const auto response_body =
                  requests.size() == 1 ? compressed : QByteArray("not-zstd");
              socket->write(QByteArray("HTTP/1.1 200 OK\r\n"
                                       "Content-Type: application/json\r\n"
                                       "Content-Encoding: zstd\r\n"
                                       "ETag: \"sync-v1\"\r\n"
                                       "Content-Length: ") +
                            QByteArray::number(response_body.size()) +
                            QByteArray("\r\nConnection: close\r\n\r\n") +
                            response_body);
              socket->disconnectFromHost();
            });
  });

  MapHubApiClient client(
      QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()),
      QStringLiteral("test-token"));
  QEventLoop loop;
  bool decoded = false;
  MapHubApiClient::Error corrupt_error;
  client.workingFile(
      map_id, QStringLiteral("\"sync-v0\""),
      [&](const QJsonObject &state, const QString &etag, bool not_modified,
          const MapHubApiClient::Error &error) {
        QVERIFY2(!error, qPrintable(error.message));
        QVERIFY(!not_modified);
        QCOMPARE(etag, QStringLiteral("\"sync-v1\""));
        QCOMPARE(state.value(QStringLiteral("working_file"))
                     .toObject()
                     .value(QStringLiteral("generation"))
                     .toInt(),
                 3);
        decoded = true;
        client.workingFile(map_id, {},
                           [&](const QJsonObject &, const QString &, bool,
                               const MapHubApiClient::Error &error) {
                             corrupt_error = error;
                             loop.quit();
                           });
      });
  QTimer::singleShot(5000, &loop, &QEventLoop::quit);
  loop.exec();

  QVERIFY(decoded);
  QCOMPARE(corrupt_error.code, QStringLiteral("invalid_compressed_response"));
  QCOMPARE(requests.size(), 2);
  QVERIFY(requests[0].startsWith(
      "GET /api/v2/maps/60000000-0000-4000-8000-000000000081/working-file "));
  QVERIFY(requests[0].toLower().contains("accept-encoding: zstd"));
  QVERIFY(requests[0].toLower().contains("if-none-match: \"sync-v0\""));
  QVERIFY(requests[0].contains("Authorization: Bearer test-token"));
}

void MapHubWorkspaceTest::initTestCase() {
  QCoreApplication::setOrganizationName(QStringLiteral("OpenOrienteeringTest"));
  QCoreApplication::setApplicationName(QStringLiteral("MapperMapHubTest"));
  QStandardPaths::setTestModeEnabled(true);
  static QTemporaryDir record_directory;
  QVERIFY(record_directory.isValid());
  qputenv("MAPPER_MANAGED_WORKSPACE_ROOT", record_directory.path().toUtf8());
  qputenv("MAPPER_MAP_HUB_SYNC_ROOT", record_directory.path().toUtf8());
  qputenv("MAPPER_MAP_HUB_READ_ONLY_ROOT", record_directory.path().toUtf8());
}

void MapHubWorkspaceTest::storesMacCredentialsInOwnerOnlyFile() {
#if !defined(Q_OS_MACOS)
  QSKIP("macOS-specific credential backend");
#else
  const auto server = QStringLiteral("https://credential-%1.example.test")
                          .arg(QUuid::createUuid().toString(QUuid::Id128));
  const auto token = QStringLiteral("test-map-hub-token");
  const auto path =
      QDir(QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation))
          .filePath(QStringLiteral("credentials/map-hub-%1.token")
                        .arg(MapHubCredentials::accountName(server)));

  auto stored = MapHubCredentials::writeToken(server, token);
  QVERIFY2(stored, qPrintable(stored.error));
  QVERIFY(stored.used_fallback);
  QCOMPARE(stored.token, token);
  QVERIFY(QFileInfo::exists(path));
  const auto unsafe_permissions =
      QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ExeGroup |
      QFileDevice::ReadOther | QFileDevice::WriteOther | QFileDevice::ExeOther;
  QVERIFY(!(QFileInfo(path).permissions() & unsafe_permissions));

  auto read = MapHubCredentials::readToken(server);
  QVERIFY2(read, qPrintable(read.error));
  QVERIFY(read.used_fallback);
  QCOMPARE(read.token, token);

  auto removed = MapHubCredentials::removeToken(server);
  QVERIFY2(removed, qPrintable(removed.error));
  QVERIFY(!QFileInfo::exists(path));
#endif
}

void MapHubWorkspaceTest::recordRoundTripsWithoutSecrets() {
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  auto map_path = directory.filePath(QStringLiteral("Kelsey Creek.omap"));
  QFile map(map_path);
  QVERIFY(map.open(QIODevice::WriteOnly));
  map.write("omap");
  map.close();

  ManagedMapWorkspace original;
  original.local_map_path = map_path;
  original.server_url = QStringLiteral("https://maps.example.test");
  original.organization_id = QStringLiteral("org-id");
  original.project_id = QStringLiteral("project-id");
  original.project_title = QStringLiteral("Kelsey Creek + Wilburton");
  original.work_package_id = QStringLiteral("package-id");
  original.workspace_id = QStringLiteral("workspace-id");
  original.base_revision_id = QStringLiteral("revision-id");
  original.base_sha256 = QString(64, QLatin1Char('a'));
  original.exclusive_editing = true;
  original.lease_expires_at = QDateTime::currentDateTimeUtc().addSecs(3600);
  QString error;
  QVERIFY2(ManagedMapWorkspace::save(original, &error), qPrintable(error));
  auto loaded = ManagedMapWorkspace::loadForMap(map_path, &error);
  QVERIFY2(loaded.isValid(), qPrintable(error));
  QCOMPARE(loaded.project_id, original.project_id);
  QCOMPARE(loaded.base_sha256, original.base_sha256);
  QCOMPARE(loaded.exclusive_editing, true);
  const auto found = ManagedMapWorkspace::findForWorkspace(
      original.server_url, original.workspace_id, &error);
  QVERIFY2(found.isValid(), qPrintable(error));
  QCOMPARE(QFileInfo(found.local_map_path).canonicalFilePath(),
           QFileInfo(original.local_map_path).canonicalFilePath());

  QFile record(ManagedMapWorkspace::recordPathForMap(map_path));
  QVERIFY(record.open(QIODevice::ReadOnly));
  auto bytes = record.readAll();
  QVERIFY(!bytes.contains("Bearer"));
  QVERIFY(!bytes.contains("lease_token"));
#ifdef Q_OS_UNIX
  QVERIFY(record.permissions().testFlag(QFileDevice::ReadOwner));
  QVERIFY(!record.permissions().testFlag(QFileDevice::ReadGroup));
  QVERIFY(!record.permissions().testFlag(QFileDevice::ReadOther));
#endif
}

void MapHubWorkspaceTest::recordIsBoundToCanonicalMapPath() {
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  auto first = directory.filePath(QStringLiteral("first.omap"));
  auto second = directory.filePath(QStringLiteral("second.omap"));
  for (const auto &path : {first, second}) {
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("x");
  }
  QVERIFY(ManagedMapWorkspace::recordPathForMap(first) !=
          ManagedMapWorkspace::recordPathForMap(second));
}

void MapHubWorkspaceTest::
    readOnlyDocumentRoundTripsAndRejectsPathSubstitution() {
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const auto map_path =
      directory.filePath(QStringLiteral("Luther Burbank-r7.omap"));
  const auto other_path = directory.filePath(QStringLiteral("other.omap"));
  for (const auto &path : {map_path, other_path}) {
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write("omap"), qint64(4));
  }

  MapHubReadOnlyDocument original;
  original.local_map_path = map_path;
  original.server_url = QStringLiteral("https://maps.example.test");
  original.organization_id =
      QStringLiteral("10000000-0000-4000-8000-000000000001");
  original.organization_name = QStringLiteral("Cascade Orienteering");
  original.project_id = QStringLiteral("20000000-0000-4000-8000-000000000001");
  original.project_title = QStringLiteral("Luther Burbank Park");
  original.revision_id = QStringLiteral("30000000-0000-4000-8000-000000000007");
  original.revision_number = 7;
  original.revision_sha256 = QString(64, QLatin1Char('a'));
  original.revision_size_bytes = 4;
  original.artifact_kind = QStringLiteral("omap");
  original.artifact_name = QStringLiteral("luther-burbank.omap");
  original.manifest_url =
      QStringLiteral("https://maps.example.test/api/v1/projects/"
                     "20000000-0000-4000-8000-000000000001/manifest");
  original.access_request_id =
      QStringLiteral("40000000-0000-4000-8000-000000000001");
  original.access_request_status = QStringLiteral("pending");
  original.last_checked_at = QDateTime::currentDateTimeUtc();

  QString error;
  QVERIFY2(MapHubReadOnlyDocument::save(original, &error), qPrintable(error));
  const auto loaded = MapHubReadOnlyDocument::loadForMap(map_path, &error);
  QVERIFY2(loaded.isValid(), qPrintable(error));
  QCOMPARE(loaded.project_id, original.project_id);
  QCOMPARE(loaded.revision_id, original.revision_id);
  QCOMPARE(loaded.access_request_status, QStringLiteral("pending"));
  QCOMPARE(loaded.revision_size_bytes, qint64(4));

  QFile record(MapHubReadOnlyDocument::recordPathForMap(map_path));
  QVERIFY(record.open(QIODevice::ReadOnly));
  const auto bytes = record.readAll();
  QVERIFY(!bytes.contains("Bearer"));
  QVERIFY(!bytes.contains("lease"));
  record.close();
#ifdef Q_OS_UNIX
  QVERIFY(record.permissions().testFlag(QFileDevice::ReadOwner));
  QVERIFY(!record.permissions().testFlag(QFileDevice::ReadGroup));
  QVERIFY(!record.permissions().testFlag(QFileDevice::ReadOther));
#endif

  QVERIFY(!MapHubReadOnlyDocument::loadForMap(other_path).isValid());
  QVERIFY(MapHubReadOnlyDocument::recordPathForMap(map_path) !=
          MapHubReadOnlyDocument::recordPathForMap(other_path));
  QVERIFY(MapHubReadOnlyDocument::removeForMap(map_path, &error));
  QVERIFY(
      !QFileInfo::exists(MapHubReadOnlyDocument::recordPathForMap(map_path)));
}

void MapHubWorkspaceTest::validatesServerTransport() {
  QVERIFY(MapHubApiClient::isAcceptableServerUrl(
      QUrl(QStringLiteral("https://maps.example.test"))));
  QVERIFY(MapHubApiClient::isAcceptableServerUrl(
      QUrl(QStringLiteral("http://localhost:8766"))));
  QVERIFY(!MapHubApiClient::isAcceptableServerUrl(
      QUrl(QStringLiteral("http://maps.example.test"))));
  QVERIFY(!MapHubApiClient::isAcceptableServerUrl(
      QUrl(QStringLiteral("https://user:secret@maps.example.test"))));
  QVERIFY(!MapHubApiClient::isAcceptableServerUrl(
      QUrl(QStringLiteral("https://maps.example.test/api"))));
  QVERIFY(!MapHubApiClient::isAcceptableServerUrl(
      QUrl(QStringLiteral("https://maps.example.test/?token=secret"))));
  QVERIFY(!MapHubApiClient::isAcceptableServerUrl(
      QUrl(QStringLiteral("file:///tmp/map"))));
}

void MapHubWorkspaceTest::hashesArtifactsExactly() {
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  auto path = directory.filePath(QStringLiteral("map.omap"));
  QFile file(path);
  QVERIFY(file.open(QIODevice::WriteOnly));
  QCOMPARE(file.write("abc"), qint64(3));
  file.close();
  QString error;
  QCOMPARE(
      MapHubApiClient::sha256ForFile(path, &error),
      QStringLiteral(
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
  QVERIFY(error.isEmpty());
}

void MapHubWorkspaceTest::storesFieldAssetsByDigest() {
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  FieldAssetStore store(directory.path());
  const auto digest = QStringLiteral(
      "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  QCOMPARE(FieldAssetStore::sha256FromResourceIdentity(
               FieldAssetStore::resourceIdentityFor(digest)),
           digest);
  QVERIFY(FieldAssetStore::resourceIdentityFor(QStringLiteral("bad")).isEmpty());

  const auto staging = store.stagingPathFor(digest);
  QVERIFY(!staging.isEmpty());
  QFile file(staging);
  QVERIFY(file.open(QIODevice::WriteOnly));
  QCOMPARE(file.write("abc"), qint64(3));
  file.close();
  QString error;
  QVERIFY2(store.promote(digest, QStringLiteral("../Morning: loop.GPX"),
                         staging, &error),
           qPrintable(error));
  QVERIFY(store.has(digest));
  const auto stored = store.pathFor(digest);
  QVERIFY(QFileInfo::exists(stored));
  QVERIFY(stored.endsWith(QStringLiteral("Morning loop.GPX")));
  QCOMPARE(MapHubApiClient::sha256ForFile(stored), digest);
}

void MapHubWorkspaceTest::completesBrowserMediatedConnection() {
  DeviceAuthorizationServer server;
  if (!server.start())
    QSKIP("The test sandbox does not permit a loopback listener");

  MapHubDeviceAuthorization authorization(server.url(),
                                          QStringLiteral("Mapper test"), this);
  QUrl verification_url;
  QString user_code;
  MapHubDeviceAuthorization::Result result;
  MapHubApiClient::Error error;
  bool complete = false;
  connect(
      &authorization, &MapHubDeviceAuthorization::verificationRequired, this,
      [&verification_url, &user_code](const QUrl &url, const QString &code) {
        verification_url = url;
        user_code = code;
      });
  connect(&authorization, &MapHubDeviceAuthorization::completed, this,
          [&result, &error,
           &complete](const MapHubDeviceAuthorization::Result &connected,
                      const MapHubApiClient::Error &connection_error) {
            result = connected;
            error = connection_error;
            complete = true;
          });

  authorization.start();
  QTRY_VERIFY_WITH_TIMEOUT(verification_url.isValid(), 3000);
  QCOMPARE(user_code, QStringLiteral("123456"));
  QCOMPARE(verification_url.host(), QStringLiteral("127.0.0.1"));
  QTRY_VERIFY_WITH_TIMEOUT(complete, 5000);
  QVERIFY2(!error, qPrintable(error.message));
  QCOMPARE(result.token, QStringLiteral("cocm_connected"));
  QCOMPARE(result.organization_name, QStringLiteral("Ethan O'Connor"));
  QCOMPARE(server.requestCount(), 3);
  QVERIFY2(server.valid(), qPrintable(server.failure()));
}

void MapHubWorkspaceTest::verifiedDownloadRequiresBoundRevisionHeaders() {
  QTcpServer server;
  if (!server.listen(QHostAddress::LocalHost))
    QSKIP("The test sandbox does not permit a loopback listener");

  const QByteArray artifact("omap");
  const auto artifact_sha = QString::fromLatin1(
      QCryptographicHash::hash(artifact, QCryptographicHash::Sha256).toHex());
  QList<QByteArray> requests;
  connect(&server, &QTcpServer::newConnection, this, [&] {
    auto *socket = server.nextPendingConnection();
    connect(socket, &QTcpSocket::readyRead, this,
            [&, socket, bytes = QByteArray{}, responded = false]() mutable {
              if (responded)
                return;
              bytes.append(socket->readAll());
              if (!bytes.contains("\r\n\r\n"))
                return;
              responded = true;
              requests.push_back(bytes);
              const auto header_size =
                  requests.size() == 1 ? QByteArray("4") : QByteArray("5");
              socket->write(
                  QByteArray("HTTP/1.1 200 OK\r\nContent-Type: "
                             "application/octet-stream\r\nContent-Length: 4\r\n"
                             "X-Artifact-SHA256: ") +
                  artifact_sha.toUtf8() + QByteArray("\r\nX-Artifact-Size: ") +
                  header_size + QByteArray("\r\nConnection: close\r\n\r\n") +
                  artifact);
              socket->disconnectFromHost();
            });
  });

  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const auto first_path = directory.filePath(QStringLiteral("verified.omap"));
  const auto second_path = directory.filePath(QStringLiteral("rejected.omap"));
  MapHubApiClient client(
      QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()),
      QStringLiteral("test-token"));
  QEventLoop loop;
  MapHubApiClient::Error first_error;
  MapHubApiClient::Error second_error;
  bool completed = false;
  auto url = QUrl(
      QStringLiteral("http://127.0.0.1:%1/artifact").arg(server.serverPort()));
  client.downloadArtifact(
      url, artifact_sha, artifact.size(), first_path,
      [&](const QString &path, const MapHubApiClient::Error &error) {
        first_error = error;
        if (error) {
          loop.quit();
          return;
        }
        QCOMPARE(path, first_path);
        client.downloadArtifact(
            url, artifact_sha, artifact.size(), second_path,
            [&](const QString &, const MapHubApiClient::Error &error) {
              second_error = error;
              completed = true;
              loop.quit();
            });
      });
  QTimer::singleShot(5000, &loop, &QEventLoop::quit);
  loop.exec();

  QVERIFY2(completed, "Artifact verification sequence timed out");
  QVERIFY2(!first_error, qPrintable(first_error.message));
  QCOMPARE(second_error.code, QStringLiteral("artifact_metadata_mismatch"));
  QFile verified(first_path);
  QVERIFY(verified.open(QIODevice::ReadOnly));
  QCOMPARE(verified.readAll(), artifact);
  QVERIFY(!QFileInfo::exists(second_path));
  QCOMPARE(requests.size(), 2);
  for (const auto &request : std::as_const(requests))
    QVERIFY(request.toLower().contains("accept-encoding: identity"));
}

void MapHubWorkspaceTest::pendingDraftRoundTripsAndCoalesces() {
  auto workspace_id = QUuid::createUuid().toString(QUuid::WithoutBraces);
  auto first_sha = QString(64, QLatin1Char('a'));
  auto first_path = MapHubSyncQueue::snapshotPath(workspace_id, first_sha);
  QVERIFY(QDir().mkpath(QFileInfo(first_path).absolutePath()));
  QFile first(first_path);
  QVERIFY(first.open(QIODevice::WriteOnly));
  QCOMPARE(first.write("first"), qint64(5));
  first.close();

  MapHubPendingDraft draft;
  draft.workspace_id = workspace_id;
  draft.local_map_path = QStringLiteral("/maps/connected.omap");
  draft.snapshot_path = first_path;
  draft.sha256 = first_sha;
  draft.size_bytes = 5;
  draft.map_revision = std::numeric_limits<quint64>::max() - 1;
  draft.expected_workspace_revision_id =
      QUuid::createUuid().toString(QUuid::WithoutBraces);
  draft.idempotency_key = MapHubSyncQueue::idempotencyKey(
      draft.workspace_id, draft.expected_workspace_revision_id, draft.sha256);
  const auto published_key = MapHubSyncQueue::idempotencyKey(
      draft.workspace_id, draft.expected_workspace_revision_id, draft.sha256,
      41, QString(64, QLatin1Char('1')), QString(64, QLatin1Char('2')));
  const auto later_published_key = MapHubSyncQueue::idempotencyKey(
      draft.workspace_id, draft.expected_workspace_revision_id, draft.sha256,
      42, QString(64, QLatin1Char('3')), QString(64, QLatin1Char('4')));
  QVERIFY(published_key != draft.idempotency_key);
  QVERIFY(later_published_key != published_key);
  draft.staged_at = QDateTime::currentDateTimeUtc();
  QString error;
  QVERIFY2(MapHubSyncQueue::save(draft, &error), qPrintable(error));
  auto loaded = MapHubSyncQueue::load(workspace_id, &error);
  QVERIFY2(loaded.isValid(), qPrintable(error));
  QCOMPARE(loaded.sha256, draft.sha256);
  QCOMPARE(loaded.map_revision, draft.map_revision);
  QCOMPARE(loaded.idempotency_key, draft.idempotency_key);

  auto second_sha = QString(64, QLatin1Char('b'));
  auto second_path = MapHubSyncQueue::snapshotPath(workspace_id, second_sha);
  QFile second(second_path);
  QVERIFY(second.open(QIODevice::WriteOnly));
  QCOMPARE(second.write("second"), qint64(6));
  second.close();
  draft.snapshot_path = second_path;
  draft.sha256 = second_sha;
  draft.size_bytes = 6;
  ++draft.map_revision;
  draft.idempotency_key = MapHubSyncQueue::idempotencyKey(
      draft.workspace_id, draft.expected_workspace_revision_id, draft.sha256);
  QVERIFY2(MapHubSyncQueue::save(draft, &error), qPrintable(error));
  QVERIFY2(MapHubSyncQueue::pruneSnapshots(workspace_id, second_path, &error),
           qPrintable(error));
  QVERIFY(!QFileInfo::exists(first_path));
  QVERIFY(QFileInfo::exists(second_path));
  QCOMPARE(MapHubSyncQueue::load(workspace_id, &error).sha256, second_sha);
}

void MapHubWorkspaceTest::pendingDraftRejectsMovedOrMissingSnapshots() {
  auto workspace_id = QUuid::createUuid().toString(QUuid::WithoutBraces);
  MapHubPendingDraft draft;
  draft.workspace_id = workspace_id;
  draft.local_map_path = QStringLiteral("/maps/connected.omap");
  draft.snapshot_path = QStringLiteral("/tmp/not-content-addressed.omap");
  draft.sha256 = QString(64, QLatin1Char('c'));
  draft.size_bytes = 1;
  draft.map_revision = 1;
  draft.idempotency_key = QStringLiteral("mapper-draft-test");
  draft.staged_at = QDateTime::currentDateTimeUtc();
  QString error;
  QVERIFY(!MapHubSyncQueue::save(draft, &error));
  QVERIFY(!error.isEmpty());
}

void MapHubWorkspaceTest::relocatesStaleIosWorkspaceRoots() {
  const auto current_documents =
      QStringLiteral("/var/mobile/Containers/Data/Application/NEW/Documents");
  QCOMPARE(
      relocatedIosMapHubWorkspaceRoot(
          QStringLiteral(
              "/var/mobile/Containers/Data/Application/OLD/Documents/Mapper "
              "Workspaces"),
          current_documents),
      current_documents + QStringLiteral("/Mapper Workspaces"));
  QCOMPARE(
      relocatedIosMapHubWorkspaceRoot(
          QStringLiteral(
              "/private/var/mobile/Containers/Data/Application/OLD/Documents/"
              "Mapper Workspaces/Kelsey Creek"),
          current_documents),
      current_documents + QStringLiteral("/Mapper Workspaces/Kelsey Creek"));
  QCOMPARE(relocatedIosMapHubWorkspaceRoot(
               QStringLiteral("/Users/mapper/Documents/Mapper Workspaces"),
               current_documents),
           QStringLiteral("/Users/mapper/Documents/Mapper Workspaces"));
}

void MapHubWorkspaceTest::relocatesNeverCreatedLegacyWorkspaceRoot() {
  QTemporaryDir temp;
  QVERIFY(temp.isValid());
  auto const legacy = temp.filePath(QStringLiteral("Documents/Mapper Workspaces"));
  auto const fresh = temp.filePath(QStringLiteral("Mapper Workspaces"));
  // The dialog saved the old default it showed, but it was never created.
  QCOMPARE(relocatedLegacyMapHubWorkspaceRoot(legacy, legacy, fresh), fresh);
  QCOMPARE(relocatedLegacyMapHubWorkspaceRoot(legacy + QStringLiteral("/"),
                                              legacy, fresh),
           fresh);
  // A folder someone chose, or the old default once it holds workspaces,
  // stays where it is.
  auto const chosen = temp.filePath(QStringLiteral("Elsewhere"));
  QCOMPARE(relocatedLegacyMapHubWorkspaceRoot(chosen, legacy, fresh), chosen);
  QVERIFY(QDir().mkpath(legacy));
  QCOMPARE(relocatedLegacyMapHubWorkspaceRoot(legacy, legacy, fresh), legacy);
}

void MapHubWorkspaceTest::explainsUnusableWorkspaceFolders() {
  QTemporaryDir temp;
  QVERIFY(temp.isValid());

  auto const good = temp.filePath(QStringLiteral("a/b/Mapper Workspaces"));
  QCOMPARE(prepareMapHubWorkspaceRoot(good), QString{});
  QVERIFY(QFileInfo(good).isDir());
  QCOMPARE(QDir(good).entryList(QDir::AllEntries | QDir::Hidden |
                                QDir::NoDotAndDotDot),
           QStringList{});  // the write probe leaves nothing behind

  QFile blocker(temp.filePath(QStringLiteral("blocker")));
  QVERIFY(blocker.open(QIODevice::WriteOnly));
  blocker.close();
  for (auto const &bad : QStringList{blocker.fileName(),
                                      blocker.fileName() + QStringLiteral("/inside")}) {
    auto const message = prepareMapHubWorkspaceRoot(bad);
    QVERIFY2(message.contains(QDir::toNativeSeparators(bad)), qPrintable(message));
    // The folder line is followed by a reason.
    auto const lines = message.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    QVERIFY2(lines.size() >= 3 && !lines.at(2).trimmed().isEmpty(),
             qPrintable(message));
  }

#ifndef Q_OS_WIN
  auto const locked = temp.filePath(QStringLiteral("locked"));
  QVERIFY(QDir().mkpath(locked));
  QVERIFY(QFile::setPermissions(locked, QFileDevice::ReadOwner |
                                            QFileDevice::ExeOwner));
  if (QFile probe(QDir(locked).filePath(QStringLiteral("p")));
      probe.open(QIODevice::WriteOnly)) {
    probe.remove();
    QSKIP("Running with privileges that ignore folder permissions");
  }
  for (auto const &bad : QStringList{locked, locked + QStringLiteral("/sub")}) {
    auto const message = prepareMapHubWorkspaceRoot(bad);
    QVERIFY2(message.contains(bad), qPrintable(message));
    QVERIFY2(message.contains(qt_error_string(EACCES)), qPrintable(message));
  }
  QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                    QFileDevice::ExeOwner);
#endif
}

void MapHubWorkspaceTest::preservesPublishedTileMatrixLimits() {
  QJsonArray limits{
      QJsonObject{{QStringLiteral("tileMatrix"), QStringLiteral("1")},
                  {QStringLiteral("minTileRow"), 0},
                  {QStringLiteral("maxTileRow"), 1},
                  {QStringLiteral("minTileCol"), 0},
                  {QStringLiteral("maxTileCol"), 1}},
  };
  QJsonObject matrix_set{
      {QStringLiteral("id"), QStringLiteral("native-epsg-6596")},
      {QStringLiteral("crs"), QStringLiteral("EPSG:6596")},
      {QStringLiteral("orderedAxes"),
       QJsonArray{QStringLiteral("E"), QStringLiteral("N")}},
      {QStringLiteral("tileMatrices"),
       QJsonArray{
           QJsonObject{
               {QStringLiteral("id"), QStringLiteral("0")},
               {QStringLiteral("scaleDenominator"), 3265.7208171559198},
               {QStringLiteral("cellSize"), 0.9144018288036575},
               {QStringLiteral("pointOfOrigin"), QJsonArray{394500.0, 67400.0}},
               {QStringLiteral("cornerOfOrigin"), QStringLiteral("topLeft")},
               {QStringLiteral("tileWidth"), 256},
               {QStringLiteral("tileHeight"), 256},
               {QStringLiteral("matrixWidth"), 1},
               {QStringLiteral("matrixHeight"), 1},
           },
           QJsonObject{
               {QStringLiteral("id"), QStringLiteral("1")},
               {QStringLiteral("scaleDenominator"), 1632.8604085779599},
               {QStringLiteral("cellSize"), 0.45720091440182875},
               {QStringLiteral("pointOfOrigin"), QJsonArray{394500.0, 67400.0}},
               {QStringLiteral("cornerOfOrigin"), QStringLiteral("topLeft")},
               {QStringLiteral("tileWidth"), 256},
               {QStringLiteral("tileHeight"), 256},
               {QStringLiteral("matrixWidth"), 2},
               {QStringLiteral("matrixHeight"), 2},
           }}},
  };
  // The ring is wrapped as a QJsonValue: brace-initializing a QJsonArray from
  // a single QJsonArray element selects the copy constructor on MSVC and
  // older Clang (CWG 1467/2137), flattening the polygon's nesting.
  QJsonArray coverage_ring{QJsonArray{-122.24, 47.56},
                           QJsonArray{-122.22, 47.56},
                           QJsonArray{-122.22, 47.58},
                           QJsonArray{-122.24, 47.58},
                           QJsonArray{-122.24, 47.56}};
  QJsonObject coverage{
      {QStringLiteral("type"), QStringLiteral("Polygon")},
      {QStringLiteral("coordinates"), QJsonArray{QJsonValue{coverage_ring}}},
  };
  QJsonObject manifest{
      {QStringLiteral("id"), QStringLiteral("project-id")},
      {QStringLiteral("imagery_generation"), QStringLiteral("generation-a")},
      {QStringLiteral("title"), QStringLiteral("Kelsey Creek–Wilburton Hill")},
      {QStringLiteral("tile_layers"),
       QJsonArray{QJsonObject{
           {QStringLiteral("id"), QStringLiteral("intensity")},
           {QStringLiteral("generation_token"), QString(64, QLatin1Char('a'))},
           {QStringLiteral("title"), QStringLiteral("All-return intensity")},
           {QStringLiteral("type"), QStringLiteral("raster")},
           {QStringLiteral("url_template"),
            QStringLiteral(
                "https://maps.example.test/api/v1/tiles/{z}/{x}/{y}.png")},
           {QStringLiteral("min_zoom"), 0},
           {QStringLiteral("max_zoom"), 1},
           {QStringLiteral("format"), QStringLiteral("image/png")},
           {QStringLiteral("tile_matrix_set"), matrix_set},
           {QStringLiteral("tile_matrix_limits"), limits},
           {QStringLiteral("coverage"), coverage},
           {QStringLiteral("coverage_crs"), QStringLiteral("EPSG:4326")},
           {QStringLiteral("category"), QStringLiteral("elevation")},
           {QStringLiteral("start_date"), QStringLiteral("2025-01-01")},
           {QStringLiteral("end_date"), QStringLiteral("2025-12-31")},
           {QStringLiteral("resampling"), QStringLiteral("bilinear")},
           {QStringLiteral("empty_http_status_codes"), QJsonArray{204, 404}},
           {QStringLiteral("source_raster"),
            QJsonObject{
                {QStringLiteral("artifact_id"), QStringLiteral("artifact-id")},
                {QStringLiteral("crs"), QStringLiteral("EPSG:6596")},
                {QStringLiteral("pixel_size"), 0.45720091440182875},
                {QStringLiteral("download_url"),
                 QStringLiteral("https://maps.example.test/api/v1/artifacts/"
                                "artifact-id/download")},
            }},
       }}},
  };
  QString error;
  auto document = MapHubImageryCatalog::catalogDocument(
      manifest,
      QStringLiteral(
          "https://maps.example.test/api/v1/projects/project-id/manifest"),
      &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  auto source =
      document.value(QStringLiteral("sources")).toArray().at(0).toObject();
  QCOMPARE(source.value(QStringLiteral("tileMatrixLimits")).toArray(), limits);
  QCOMPARE(source.value(QStringLiteral("tileMatrixSet")).toObject(),
           matrix_set);
  QCOMPARE(source.value(QStringLiteral("coverage")).toObject(), coverage);
  QCOMPARE(source.value(QStringLiteral("format")).toString(),
           QStringLiteral("image/png"));
  auto source_raster = source.value(QStringLiteral("extensions"))
                           .toObject()
                           .value(QStringLiteral("org.cascadeoc.maphub"))
                           .toObject()
                           .value(QStringLiteral("sourceRaster"))
                           .toObject();
  QCOMPARE(source_raster.value(QStringLiteral("crs")).toString(),
           QStringLiteral("EPSG:6596"));
  auto result = imagery::OicCatalogReader::read(
      QJsonDocument(document).toJson(QJsonDocument::Compact));
  QVERIFY2(result.accepted(),
           qPrintable(result.diagnostics.isEmpty()
                          ? QStringLiteral("catalog rejected without a diagnostic")
                          : result.diagnostics.first().displayText()));
  QCOMPARE(result.supportedSourceCount(), qsizetype(1));
  QCOMPARE(result.catalog.sources.at(0).resolved_source->tile_matrix_set.crs,
           QStringLiteral("EPSG:6596"));
  QCOMPARE(result.catalog.sources.at(0)
               .resolved_source->request.empty_http_status_codes,
           QVector<int>({204, 404}));
  QCOMPARE(result.catalog.sources.at(0).tile_limit_definitions.size(),
           qsizetype(1));
  QCOMPARE(result.catalog.sources.at(0)
               .extensions.value(QStringLiteral("org.cascadeoc.maphub"))
               .toObject()
               .value(QStringLiteral("sourceRaster"))
               .toObject()
               .value(QStringLiteral("artifact_id"))
               .toString(),
           QStringLiteral("artifact-id"));
}

void MapHubWorkspaceTest::preservesNativeAndWebMercatorMatrixSemantics() {
  QJsonObject manifest{
      {QStringLiteral("id"), QStringLiteral("project-id")},
      {QStringLiteral("title"), QStringLiteral("Luther Burbank")},
      {QStringLiteral("imagery_generation"), QStringLiteral("generation-1")},
      {QStringLiteral("tile_layers"),
       QJsonArray{QJsonObject{
           {QStringLiteral("id"), QStringLiteral("street")},
           {QStringLiteral("generation_token"), QString(64, QLatin1Char('a'))},
           {QStringLiteral("title"), QStringLiteral("Street tiles")},
           {QStringLiteral("type"), QStringLiteral("raster")},
           {QStringLiteral("url_template"),
            QStringLiteral("https://maps.example.test/tiles/{z}/{x}/{y}.png")},
           {QStringLiteral("format"), QStringLiteral("image/png")},
           {QStringLiteral("min_zoom"), 0},
           {QStringLiteral("max_zoom"), 19},
           {QStringLiteral("tile_matrix_set"),
            QStringLiteral("WebMercatorQuad")},
       }}},
  };
  QString error;
  auto first = MapHubImageryCatalog::catalogDocument(
      manifest, QStringLiteral("https://maps.example.test/manifest"), &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  auto source =
      first.value(QStringLiteral("sources")).toArray().at(0).toObject();
  QCOMPARE(
      source.value(QStringLiteral("tileMatrixSetURI")).toString(),
      QStringLiteral(
          "http://www.opengis.net/def/tilematrixset/OGC/1.0/WebMercatorQuad"));
  QVERIFY(!source.contains(QStringLiteral("tileMatrixSet")));
  auto read = imagery::OicCatalogReader::read(
      QJsonDocument(first).toJson(QJsonDocument::Compact));
  QCOMPARE(read.supportedSourceCount(), qsizetype(1));
  QCOMPARE(read.catalog.sources.at(0).resolved_source->tile_matrix_set.crs,
           QStringLiteral("EPSG:3857"));

  auto changed = manifest;
  changed.insert(QStringLiteral("imagery_generation"),
                 QStringLiteral("generation-2"));
  auto layers = changed.value(QStringLiteral("tile_layers")).toArray();
  auto layer = layers.at(0).toObject();
  layer.insert(QStringLiteral("generation_token"),
               QString(64, QLatin1Char('b')));
  layers.replace(0, layer);
  changed.insert(QStringLiteral("tile_layers"), layers);
  auto second = MapHubImageryCatalog::catalogDocument(
      changed, QStringLiteral("https://maps.example.test/manifest"), &error);
  QCOMPARE(first.value(QStringLiteral("id")),
           second.value(QStringLiteral("id")));
  QVERIFY(first.value(QStringLiteral("revision")) !=
          second.value(QStringLiteral("revision")));
  QCOMPARE(second.value(QStringLiteral("sources")).toArray().size(), 1);
}

void MapHubWorkspaceTest::rejectsManifestLayersWithoutMatrixMetadata() {
  QJsonObject manifest{
      {QStringLiteral("id"), QStringLiteral("project-id")},
      {QStringLiteral("title"), QStringLiteral("Luther Burbank")},
      {QStringLiteral("tile_layers"),
       QJsonArray{QJsonObject{
           {QStringLiteral("id"), QStringLiteral("native")},
           {QStringLiteral("generation_token"), QString(64, QLatin1Char('a'))},
           {QStringLiteral("title"), QStringLiteral("Native LiDAR")},
           {QStringLiteral("type"), QStringLiteral("raster")},
           {QStringLiteral("url_template"),
            QStringLiteral("https://maps.example.test/tiles/{z}/{x}/{y}.png")},
           {QStringLiteral("format"), QStringLiteral("image/png")},
       }}},
  };
  QString error;
  QVERIFY(MapHubImageryCatalog::catalogDocument(
              manifest, QStringLiteral("https://maps.example.test/manifest"),
              &error)
              .isEmpty());
  QVERIFY(error.contains(QStringLiteral("will not guess a CRS")));
}

void MapHubWorkspaceTest::
    replacesAuthorizedProjectCatalogsWithoutStaleEntries() {
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  imagery::TileNetworkManager::Config network_config;
  network_config.cache_directory = directory.filePath(QStringLiteral("cache"));
  network_config.max_retries = 0;
  imagery::TileNetworkManager network(network_config);
  imagery::ImageryCatalogRepository repository(
      directory.filePath(QStringLiteral("catalogs")), &network);
  QSignalSpy operations(&repository,
                        &imagery::ImageryCatalogRepository::operationFinished);

  auto layer = [](QString project_id, QString layer_id, QString generation) {
    return QJsonObject{
        {QStringLiteral("id"), layer_id},
        {QStringLiteral("generation_token"), generation},
        {QStringLiteral("project_id"), project_id},
        {QStringLiteral("project_title"),
         QString(QStringLiteral("Project ") + project_id)},
        {QStringLiteral("title"), QStringLiteral("Aerial")},
        {QStringLiteral("type"), QStringLiteral("raster")},
        {QStringLiteral("url_template"),
         QString(QStringLiteral("https://maps.example.test/tiles/") +
                 project_id + QStringLiteral("/{z}/{x}/{y}.png"))},
        {QStringLiteral("format"), QStringLiteral("image/png")},
        {QStringLiteral("scheme"), QStringLiteral("xyz")},
        {QStringLiteral("tile_matrix_set_uri"),
         QStringLiteral("http://www.opengis.net/def/tilematrixset/OGC/1.0/"
                        "WebMercatorQuad")},
        {QStringLiteral("min_zoom"), 0},
        {QStringLiteral("max_zoom"), 19},
        {QStringLiteral("coverage_bbox"),
         QJsonArray{-122.3, 47.5, -122.2, 47.6}},
        {QStringLiteral("coverage_crs"), QStringLiteral("EPSG:4326")},
        {QStringLiteral("empty_http_status_codes"), QJsonArray{204, 404}},
    };
  };
  auto shared_layer = layer(QString(), QStringLiteral("shared-layer"),
                            QString(64, QLatin1Char('d')));
  shared_layer.insert(QStringLiteral("project_id"),
                      QJsonValue(QJsonValue::Null));
  shared_layer.insert(QStringLiteral("project_title"),
                      QJsonValue(QJsonValue::Null));
  QJsonObject first{
      {QStringLiteral("schema_version"), 1},
      {QStringLiteral("catalog_generation"), QString(64, QLatin1Char('a'))},
      {QStringLiteral("layers"),
       QJsonArray{layer(QStringLiteral("project-a"), QStringLiteral("layer-a"),
                        QString(64, QLatin1Char('a'))),
                  layer(QStringLiteral("project-b"), QStringLiteral("layer-b"),
                        QString(64, QLatin1Char('b'))),
                  shared_layer}},
  };
  auto batch = MapHubImageryCatalog::installAuthorizedCatalog(
      first, QStringLiteral("https://maps.example.test/api/v1/imagery/catalog"),
      &repository);
  QVERIFY2(batch.error.isEmpty(), qPrintable(batch.error));
  QCOMPARE(batch.operation_ids.size(), 3);
  QTRY_COMPARE_WITH_TIMEOUT(operations.size(), 3, 3000);
  QTRY_COMPARE_WITH_TIMEOUT(repository.snapshot()->catalogs.size(), 3, 3000);

  auto replacement_layer =
      layer(QStringLiteral("project-a"), QStringLiteral("layer-a"),
            QString(64, QLatin1Char('c')));
  replacement_layer.insert(QStringLiteral("title"),
                           QStringLiteral("New aerial"));
  QJsonObject second{
      {QStringLiteral("schema_version"), 1},
      {QStringLiteral("catalog_generation"), QString(64, QLatin1Char('b'))},
      {QStringLiteral("layers"), QJsonArray{replacement_layer}},
  };
  batch = MapHubImageryCatalog::installAuthorizedCatalog(
      second,
      QStringLiteral("https://maps.example.test/api/v1/imagery/catalog"),
      &repository);
  QVERIFY2(batch.error.isEmpty(), qPrintable(batch.error));
  QCOMPARE(batch.operation_ids.size(), 3);
  QTRY_COMPARE_WITH_TIMEOUT(operations.size(), 6, 3000);
  QTRY_COMPARE_WITH_TIMEOUT(repository.snapshot()->catalogs.size(), 1, 3000);
  QCOMPARE(repository.snapshot()
               ->catalogs.first()
               .read_result.catalog.sources.size(),
           1);
  QCOMPARE(repository.snapshot()
               ->catalogs.first()
               .read_result.catalog.sources.first()
               .metadata.name,
           QStringLiteral("New aerial"));
}

void MapHubWorkspaceTest::carriesValidatedCogMetadata() {
  auto const token = QString(64, QLatin1Char('e'));
  auto const cog_token = QString(64, QLatin1Char('f'));
  QJsonObject map_studio_template{
      {QStringLiteral("id"), QStringLiteral("t7")},
      {QStringLiteral("map_id"), QStringLiteral("m1")},
      {QStringLiteral("title"), QStringLiteral("Orthophoto")},
      {QStringLiteral("generation_token"), token},
      {QStringLiteral("tile_url_template"),
       QString(QStringLiteral("https://maps.example.test/api/v2/templates/t7/") +
               token + QStringLiteral("/{z}/{x}/{y}.png"))},
      {QStringLiteral("format"), QStringLiteral("image/png")},
      {QStringLiteral("min_zoom"), 10},
      {QStringLiteral("max_zoom"), 18},
      {QStringLiteral("cog"),
       QJsonObject{
           {QStringLiteral("url"),
            QString(QStringLiteral("https://maps.example.test/api/v2/templates/t7/") +
                    cog_token + QStringLiteral("/cog.tif"))},
           {QStringLiteral("crs"), QStringLiteral("EPSG:6596")},
           {QStringLiteral("size_bytes"), 123456789},
           {QStringLiteral("width"), 20000},
           {QStringLiteral("height"), 16000},
           {QStringLiteral("bands"), 3},
           {QStringLiteral("data_type"), QStringLiteral("Byte")},
           {QStringLiteral("bounds_native"), QJsonArray{1.0, 2.0, 3.0, 4.0}},
           {QStringLiteral("etag"),
            QString(QLatin1Char('"') + cog_token + QLatin1Char('"'))},
       }},
  };
  auto const manifest_url =
      QStringLiteral("https://maps.example.test/api/v2/maps/m1");
  auto const map = QJsonObject{{QStringLiteral("id"), QStringLiteral("m1")},
                               {QStringLiteral("title"), QStringLiteral("M")}};

  auto cogOf = [&](const QJsonObject &t) {
    auto const manifest =
        MapHubImageryCatalog::manifestFromMapStudio(map, QJsonArray{t});
    QString error;
    auto const document =
        MapHubImageryCatalog::catalogDocument(manifest, manifest_url, &error);
    if (!error.isEmpty() || document.isEmpty())
      return QJsonObject{{QStringLiteral("failed"), error}};
    auto const source =
        document.value(QStringLiteral("sources")).toArray().first().toObject();
    // The tile layer always remains.
    if (source.value(QStringLiteral("tiles")).toArray().size() != 1)
      return QJsonObject{{QStringLiteral("failed"), QStringLiteral("tiles")}};
    return source.value(QStringLiteral("extensions"))
        .toObject()
        .value(QStringLiteral("org.cascadeoc.maphub"))
        .toObject()
        .value(QStringLiteral("cog"))
        .toObject();
  };

  auto const cog = cogOf(map_studio_template);
  QVERIFY2(!cog.contains(QStringLiteral("failed")),
           qPrintable(cog.value(QStringLiteral("failed")).toString()));
  QCOMPARE(cog.value(QStringLiteral("url")).toString(),
           QString(QStringLiteral("https://maps.example.test/api/v2/templates/t7/") +
                   cog_token + QStringLiteral("/cog.tif")));
  QCOMPARE(cog.value(QStringLiteral("dataType")).toString(),
           QStringLiteral("Byte"));
  QCOMPARE(cog.value(QStringLiteral("crs")).toString(),
           QStringLiteral("EPSG:6596"));
  QCOMPARE(cog.value(QStringLiteral("sizeBytes")).toDouble(), 123456789.0);
  QCOMPARE(cog.value(QStringLiteral("bands")).toInt(), 3);
  QCOMPARE(cog.value(QStringLiteral("boundsNative")).toArray().size(), 4);

  // The installed catalog keeps the extension object.
  {
    auto const manifest = MapHubImageryCatalog::manifestFromMapStudio(
        map, QJsonArray{map_studio_template});
    auto const document =
        MapHubImageryCatalog::catalogDocument(manifest, manifest_url);
    auto const read = imagery::OicCatalogReader::read(
        QJsonDocument(document).toJson(QJsonDocument::Compact));
    QCOMPARE(read.catalog.sources.size(), 1);
    QCOMPARE(read.catalog.sources.first()
                 .extensions.value(QStringLiteral("org.cascadeoc.maphub"))
                 .toObject()
                 .value(QStringLiteral("cog"))
                 .toObject()
                 .value(QStringLiteral("url"))
                 .toString(),
             cog.value(QStringLiteral("url")).toString());
  }

  // An unusable COG is dropped; the tiles stay.
  auto with_cog_field = [&](const QString &key, const QJsonValue &value) {
    auto t = map_studio_template;
    auto c = t.value(QStringLiteral("cog")).toObject();
    if (value.isUndefined())
      c.remove(key);
    else
      c.insert(key, value);
    t.insert(QStringLiteral("cog"), c);
    return t;
  };
  for (auto const &t : {
           with_cog_field(QStringLiteral("url"),
                          QStringLiteral("https://elsewhere.example.test/a/cog.tif")),
           with_cog_field(QStringLiteral("url"),
                          QStringLiteral("http://maps.example.test/a/cog.tif")),
           with_cog_field(QStringLiteral("url"),
                          QStringLiteral("https://maps.example.test:8443/a/cog.tif")),
           with_cog_field(QStringLiteral("url"),
                          QStringLiteral("https://maps.example.test/a/cog.tif?token=x")),
           with_cog_field(QStringLiteral("url"),
                          QStringLiteral("https://user@maps.example.test/a/cog.tif")),
           with_cog_field(QStringLiteral("size_bytes"), 0),
           with_cog_field(QStringLiteral("size_bytes"), QJsonValue::Undefined),
           with_cog_field(QStringLiteral("data_type"), QJsonValue::Undefined),
           with_cog_field(QStringLiteral("crs"), QJsonValue::Undefined),
       }) {
    auto const dropped = cogOf(t);
    QVERIFY2(!dropped.contains(QStringLiteral("failed")),
             qPrintable(dropped.value(QStringLiteral("failed")).toString()));
    QVERIFY(dropped.isEmpty());
  }

  // Amendment 1: the stable, tokenless route is kept exactly as given.
  auto const stable_url =
      QStringLiteral("https://maps.example.test/api/v2/templates/t7/cog.tif");
  QCOMPARE(cogOf(with_cog_field(QStringLiteral("url"), stable_url))
               .value(QStringLiteral("url"))
               .toString(),
           stable_url);

  auto without = map_studio_template;
  without.insert(QStringLiteral("cog"), QJsonValue(QJsonValue::Null));
  QVERIFY(cogOf(without).isEmpty());
}

void MapHubWorkspaceTest::keepsRasterCatalogWithVectorTemplates() {
  auto const raster_token = QString(64, QLatin1Char('a'));
  auto const vector_token = QString(64, QLatin1Char('b'));
  QJsonObject raster{
      {QStringLiteral("id"), QStringLiteral("r1")},
      {QStringLiteral("kind"), QStringLiteral("raster")},
      {QStringLiteral("map_id"), QStringLiteral("m1")},
      {QStringLiteral("title"), QStringLiteral("Hillshade")},
      {QStringLiteral("generation_token"), raster_token},
      {QStringLiteral("tile_url_template"),
       QString(QStringLiteral("https://maps.example.test/api/v2/templates/r1/") +
               raster_token + QStringLiteral("/{z}/{x}/{y}.png"))},
      {QStringLiteral("format"), QStringLiteral("image/png")},
      {QStringLiteral("min_zoom"), 10},
      {QStringLiteral("max_zoom"), 18},
      {QStringLiteral("vector"), QJsonValue(QJsonValue::Null)},
  };
  auto vector_object = QJsonObject{
      {QStringLiteral("url"),
       QString(QStringLiteral("https://maps.example.test/api/v2/templates/v1/") +
               vector_token + QStringLiteral("/layer.fgb"))},
      {QStringLiteral("crs"), QStringLiteral("EPSG:6596")},
      {QStringLiteral("size_bytes"), 4567890},
      {QStringLiteral("feature_count"), 81234},
      {QStringLiteral("geometry_type"), QStringLiteral("LineString")},
      {QStringLiteral("bounds_native"), QJsonArray{1.0, 2.0, 3.0, 4.0}},
  };
  QJsonObject vector{
      {QStringLiteral("id"), QStringLiteral("v1")},
      {QStringLiteral("kind"), QStringLiteral("vector")},
      {QStringLiteral("map_id"), QStringLiteral("m1")},
      {QStringLiteral("title"), QStringLiteral("Contours")},
      {QStringLiteral("description"), QStringLiteral("0.5 m interval")},
      {QStringLiteral("generation_token"), vector_token},
      {QStringLiteral("tile_url_template"), QJsonValue(QJsonValue::Null)},
      {QStringLiteral("format"), QStringLiteral("application/flatgeobuf")},
      {QStringLiteral("min_zoom"), 0},
      {QStringLiteral("max_zoom"), 0},
      {QStringLiteral("vector"), vector_object},
  };
  auto const server = QStringLiteral("https://maps.example.test");
  auto const map = QJsonObject{{QStringLiteral("id"), QStringLiteral("m1")},
                               {QStringLiteral("title"), QStringLiteral("M")}};

  // A vector template in the listing does not invalidate the raster ones.
  QString error;
  auto const document = MapHubImageryCatalog::catalogDocument(
      MapHubImageryCatalog::manifestFromMapStudio(map, QJsonArray{raster, vector}),
      server + QStringLiteral("/api/v2/maps/m1"), &error);
  QVERIFY2(error.isEmpty(), qPrintable(error));
  auto const sources = document.value(QStringLiteral("sources")).toArray();
  QCOMPARE(sources.size(), 1);
  QCOMPARE(sources.first().toObject().value(QStringLiteral("id")).toString(),
           QStringLiteral("r1"));
  // Same for the account catalog.
  auto const account = MapHubImageryCatalog::accountCatalogFromMapStudio(
      QJsonArray{vector, raster}, {{QStringLiteral("m1"), QStringLiteral("M")}});
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  imagery::TileNetworkManager::Config network_config;
  network_config.cache_directory = directory.filePath(QStringLiteral("cache"));
  imagery::TileNetworkManager network(network_config);
  imagery::ImageryCatalogRepository repository(
      directory.filePath(QStringLiteral("catalogs")), &network);
  QSignalSpy operations(&repository,
                        &imagery::ImageryCatalogRepository::operationFinished);
  auto const batch = MapHubImageryCatalog::installAuthorizedCatalog(
      account, server + QStringLiteral("/api/v2/templates"), &repository);
  QVERIFY2(batch.error.isEmpty(), qPrintable(batch.error));
  QCOMPARE(batch.installed_sources, 1);
  QTRY_COMPARE_WITH_TIMEOUT(operations.size(), batch.operation_ids.size(), 3000);
  // A map with only vector templates has no imagery catalog.
  QVERIFY(MapHubImageryCatalog::catalogDocument(
              MapHubImageryCatalog::manifestFromMapStudio(map, QJsonArray{vector}),
              server + QStringLiteral("/api/v2/maps/m1"), &error)
              .isEmpty());
  QVERIFY(error.isEmpty());

  // The picker gets the vector layers from the same listing.
  auto const layers = MapHubImageryCatalog::vectorLayersFromMapStudio(
      QJsonArray{raster, vector}, server);
  QCOMPARE(layers.size(), 1);
  QCOMPARE(layers.first().id, QStringLiteral("v1"));
  QCOMPARE(layers.first().title, QStringLiteral("Contours"));
  QCOMPARE(layers.first().url,
           QUrl(QString(QStringLiteral("https://maps.example.test/api/v2/templates/v1/") +
                        vector_token + QStringLiteral("/layer.fgb"))));
  QCOMPARE(layers.first().crs, QStringLiteral("EPSG:6596"));
  {
    // Amendment 1: a stable, tokenless URL is kept as given.
    auto stable = vector;
    auto stable_object = vector_object;
    stable_object.insert(
        QStringLiteral("url"),
        QStringLiteral("https://maps.example.test/api/v2/templates/v1/layer.fgb"));
    stable.insert(QStringLiteral("vector"), stable_object);
    auto const stable_layers =
        MapHubImageryCatalog::vectorLayersFromMapStudio(QJsonArray{stable}, server);
    QCOMPARE(stable_layers.size(), 1);
    QCOMPARE(stable_layers.first().url,
             QUrl(QStringLiteral(
                 "https://maps.example.test/api/v2/templates/v1/layer.fgb")));
  }
  QCOMPARE(layers.first().size_bytes, qint64(4567890));
  QCOMPARE(layers.first().feature_count, qint64(81234));
  QCOMPARE(layers.first().geometry_type, QStringLiteral("LineString"));

  // Only credential-free endpoints on the exact Map Studio origin.
  for (auto const &url : {
           QStringLiteral("https://elsewhere.example.test/layer.fgb"),
           QStringLiteral("http://maps.example.test/layer.fgb"),
           QStringLiteral("https://maps.example.test:8443/layer.fgb"),
           QStringLiteral("https://maps.example.test/layer.fgb?token=x"),
           QStringLiteral("https://u@maps.example.test/layer.fgb"),
       }) {
    auto bad = vector;
    auto bad_object = vector_object;
    bad_object.insert(QStringLiteral("url"), url);
    bad.insert(QStringLiteral("vector"), bad_object);
    QVERIFY2(MapHubImageryCatalog::vectorLayersFromMapStudio(QJsonArray{bad}, server)
                 .isEmpty(),
             qPrintable(url));
  }
  auto no_size = vector;
  auto no_size_object = vector_object;
  no_size_object.remove(QStringLiteral("size_bytes"));
  no_size.insert(QStringLiteral("vector"), no_size_object);
  QVERIFY(MapHubImageryCatalog::vectorLayersFromMapStudio(QJsonArray{no_size}, server)
              .isEmpty());
  QVERIFY(MapHubImageryCatalog::vectorLayersFromMapStudio(
              QJsonArray{vector}, QStringLiteral("not a url"))
              .isEmpty());
}

QTEST_GUILESS_MAIN(MapHubWorkspaceTest)
