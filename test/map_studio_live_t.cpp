/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 *
 *    OpenOrienteering is free software: you can redistribute it and/or modify
 *    it under the terms of the GNU General Public License as published by
 *    the Free Software Foundation, either version 3 of the License, or
 *    (at your option) any later version.
 *
 *    OpenOrienteering is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    GNU General Public License for more details.
 *
 *    You should have received a copy of the GNU General Public License
 *    along with OpenOrienteering.  If not, see <http://www.gnu.org/licenses/>.
 */

/*
 * Exercises Mapper's Map Studio client against a real Cascade Map Studio
 * server (API v2, map-studio docs/mapper-api-v2.md). Skipped unless
 *   MAPPER_MAP_STUDIO_TEST_URL      e.g. http://127.0.0.1:8780
 *   MAPPER_MAP_STUDIO_TEST_TOKEN    a mapper's token
 *   MAPPER_MAP_STUDIO_TEST_TOKEN_B  a second mapper's token
 *   MAPPER_MAP_STUDIO_TEST_ADMIN    an admin's token (optional)
 * are set. map-studio's tests/run_mapper_live_test.sh starts a throwaway
 * server, creates the accounts and runs this test.
 */

#include "map_studio_live_t.h"

#include <functional>

#include <QtTest>
#include <QCryptographicHash>
#include <QDateTime>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>

#include "collaboration/map_hub_api_client.h"

using namespace OpenOrienteering;

namespace {

using Error = MapHubApiClient::Error;

struct Reply
{
	QJsonObject json;
	QString etag;
	bool not_modified = false;
	Error error;
	bool done = false;
};

/// Runs one asynchronous client call and waits for its handler.
Reply call(const std::function<void(MapHubApiClient::JsonHandler)>& start)
{
	Reply reply;
	QEventLoop loop;
	start([&](const QJsonObject& json, const Error& error) {
		reply.json = json;
		reply.error = error;
		reply.done = true;
		loop.quit();
	});
	if (!reply.done)
	{
		QTimer::singleShot(30000, &loop, &QEventLoop::quit);
		loop.exec();
	}
	return reply;
}

Reply conditional(const std::function<void(MapHubApiClient::SyncStateHandler)>& start)
{
	Reply reply;
	QEventLoop loop;
	start([&](const QJsonObject& json, const QString& etag, bool not_modified, const Error& error) {
		reply.json = json;
		reply.etag = etag;
		reply.not_modified = not_modified;
		reply.error = error;
		reply.done = true;
		loop.quit();
	});
	if (!reply.done)
	{
		QTimer::singleShot(30000, &loop, &QEventLoop::quit);
		loop.exec();
	}
	return reply;
}

QString newKey()
{
	return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

QString sha256(const QByteArray& data)
{
	return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

QString writeFile(const QTemporaryDir& dir, const QString& name, const QByteArray& data)
{
	auto const path = dir.filePath(name);
	QFile file(path);
	if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size())
		return {};
	return path;
}

QByteArray omap(const QByteArray& marker)
{
	// Map Studio stores any bytes; a minimal native map keeps its checks happy.
	return QByteArrayLiteral(
	           "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	           "<map xmlns=\"http://openorienteering.org/apps/mapper/xml/v2\" version=\"9\">"
	           "<notes>")
	       + marker
	       + QByteArrayLiteral("</notes><georeferencing scale=\"10000\"/><colors count=\"0\"/>"
	                           "<barrier version=\"6\" required=\"0.6.0\"><symbols count=\"0\"/>"
	                           "<parts count=\"1\" current=\"0\"><part name=\"default part\"><objects count=\"0\"/></part></parts>"
	                           "</barrier></map>\n");
}

}  // namespace


void MapStudioLiveTest::initTestCase()
{
	url = qEnvironmentVariable("MAPPER_MAP_STUDIO_TEST_URL");
	token_a = qEnvironmentVariable("MAPPER_MAP_STUDIO_TEST_TOKEN");
	token_b = qEnvironmentVariable("MAPPER_MAP_STUDIO_TEST_TOKEN_B");
	admin = qEnvironmentVariable("MAPPER_MAP_STUDIO_TEST_ADMIN");
	if (url.isEmpty() || token_a.isEmpty() || token_b.isEmpty())
		QSKIP("Set MAPPER_MAP_STUDIO_TEST_URL, _TOKEN and _TOKEN_B to run against a Map Studio server");
}

void MapStudioLiveTest::identifiesServerAndAccount()
{
	MapHubApiClient anonymous(url, {});
	auto const health = call([&](auto handler) { anonymous.health(handler); });
	QVERIFY2(!health.error, qPrintable(health.error.message));
	QCOMPARE(health.json.value(QStringLiteral("api")).toString(), QStringLiteral("v2"));

	MapHubApiClient a(url, token_a);
	auto const me = call([&](auto handler) { a.me(handler); });
	QVERIFY2(!me.error, qPrintable(me.error.message));
	QVERIFY(me.json.value(QStringLiteral("capabilities")).toObject()
	          .value(QStringLiteral("can_edit")).toBool());

	MapHubApiClient wrong(url, QStringLiteral("not-a-token"));
	auto const refused = call([&](auto handler) { wrong.me(handler); });
	QCOMPARE(refused.error.code, QStringLiteral("unauthorized"));
}

void MapStudioLiveTest::claimsSyncsAndPublishes()
{
	MapHubApiClient a(url, token_a);
	MapHubApiClient b(url, token_b);
	QTemporaryDir dir;
	QVERIFY(dir.isValid());

	// A new map, created idempotently.
	auto const title = QStringLiteral("Mapper live test %1").arg(QDateTime::currentMSecsSinceEpoch());
	auto const create_key = newKey();
	QJsonObject const map_request {
		{ QStringLiteral("title"), title },
		{ QStringLiteral("venue_name"), QStringLiteral("Test Park") },
		{ QStringLiteral("scale"), 10000 },
		{ QStringLiteral("canonical_epsg"), 6596 },
	};
	auto const created = call([&](auto handler) { a.createMap(map_request, create_key, handler); });
	QVERIFY2(!created.error, qPrintable(created.error.message));
	auto const map = created.json.value(QStringLiteral("map")).toObject();
	auto const map_id = map.value(QStringLiteral("id")).toString();
	QVERIFY(!QUuid(map_id).isNull());
	QVERIFY(map.value(QStringLiteral("current_revision")).isNull());
	auto const replayed = call([&](auto handler) { a.createMap(map_request, create_key, handler); });
	QCOMPARE(replayed.json.value(QStringLiteral("map")).toObject().value(QStringLiteral("id")).toString(), map_id);

	// One claim at a time.
	auto const claim = call([&](auto handler) { a.claimMap(map_id, handler); });
	QVERIFY2(!claim.error, qPrintable(claim.error.message));
	QVERIFY(claim.json.value(QStringLiteral("working_file")).isNull());
	auto const again = call([&](auto handler) { a.claimMap(map_id, handler); });
	QVERIFY2(!again.error, qPrintable(again.error.message));
	auto const taken = call([&](auto handler) { b.claimMap(map_id, handler); });
	QCOMPARE(taken.error.code, QStringLiteral("map_claimed"));

	// Working file: first upload, a replacement, and a stale replacement.
	auto const bytes1 = omap("one");
	auto const path1 = writeFile(dir, QStringLiteral("one.omap"), bytes1);
	auto const upload1 = call([&](auto handler) {
		a.uploadWorkingFile(map_id, path1, {}, {}, sha256(bytes1), QStringLiteral("test"), newKey(), handler);
	});
	QVERIFY2(!upload1.error, qPrintable(upload1.error.message));
	auto const wf1 = upload1.json.value(QStringLiteral("working_file")).toObject();
	auto const wf1_id = wf1.value(QStringLiteral("id")).toString();
	QCOMPARE(wf1.value(QStringLiteral("sha256")).toString(), sha256(bytes1));

	auto const bytes2 = omap("two");
	auto const path2 = writeFile(dir, QStringLiteral("two.omap"), bytes2);
	auto const upload2_key = newKey();
	auto const upload2 = call([&](auto handler) {
		a.uploadWorkingFile(map_id, path2, wf1_id, {}, sha256(bytes2), QStringLiteral("test"), upload2_key, handler);
	});
	QVERIFY2(!upload2.error, qPrintable(upload2.error.message));
	auto const wf2_id = upload2.json.value(QStringLiteral("working_file")).toObject().value(QStringLiteral("id")).toString();
	QVERIFY(wf2_id != wf1_id);

	auto const stale = call([&](auto handler) {
		a.uploadWorkingFile(map_id, path1, wf1_id, {}, sha256(bytes1), QStringLiteral("test"), newKey(), handler);
	});
	QCOMPARE(stale.error.code, QStringLiteral("file_version_conflict"));

	auto const wrong_sha = call([&](auto handler) {
		a.uploadWorkingFile(map_id, path1, wf2_id, {}, sha256(bytes2), QStringLiteral("test"), newKey(), handler);
	});
	QCOMPARE(wrong_sha.error.code, QStringLiteral("invalid_request"));

	// Conditional polling.
	auto const state = conditional([&](auto handler) { a.workingFile(map_id, {}, handler); });
	QVERIFY2(!state.error, qPrintable(state.error.message));
	QCOMPARE(state.json.value(QStringLiteral("working_file")).toObject().value(QStringLiteral("id")).toString(), wf2_id);
	QVERIFY(!state.etag.isEmpty());
	auto const unchanged = conditional([&](auto handler) { a.workingFile(map_id, state.etag, handler); });
	QVERIFY2(!unchanged.error, qPrintable(unchanged.error.message));
	QVERIFY(unchanged.not_modified);

	// The second mapper may not touch a map it has not claimed.
	auto const not_mine = call([&](auto handler) {
		b.uploadWorkingFile(map_id, path2, wf2_id, {}, sha256(bytes2), QStringLiteral("test"), newKey(), handler);
	});
	QCOMPARE(not_mine.error.code, QStringLiteral("not_claimed"));

	// Publish, idempotently.
	auto const publish_key = newKey();
	auto const published = call([&](auto handler) {
		a.publish(map_id, wf2_id, QStringLiteral("first"), QStringLiteral("Live test"), false, publish_key, handler);
	});
	QVERIFY2(!published.error, qPrintable(published.error.message));
	auto const revision = published.json.value(QStringLiteral("revision")).toObject();
	QCOMPARE(revision.value(QStringLiteral("number")).toInt(), 1);
	QCOMPARE(revision.value(QStringLiteral("sha256")).toString(), sha256(bytes2));
	auto const replay = call([&](auto handler) {
		a.publish(map_id, wf2_id, QStringLiteral("first"), QStringLiteral("Live test"), false, publish_key, handler);
	});
	QVERIFY2(!replay.error, qPrintable(replay.error.message));
	QCOMPARE(replay.json.value(QStringLiteral("revision")).toObject().value(QStringLiteral("id")).toString(),
	         revision.value(QStringLiteral("id")).toString());
	auto const mismatch = call([&](auto handler) {
		a.publish(map_id, wf2_id, QStringLiteral("other"), QStringLiteral("Different"), false, publish_key, handler);
	});
	QCOMPARE(mismatch.error.code, QStringLiteral("idempotency_mismatch"));

	// The map lists its current revision and claim; the download is bound to it.
	auto const details = call([&](auto handler) { a.mapDetails(map_id, handler); });
	QVERIFY2(!details.error, qPrintable(details.error.message));
	auto const listed = details.json.value(QStringLiteral("map")).toObject();
	auto const current = listed.value(QStringLiteral("current_revision")).toObject();
	QCOMPARE(current.value(QStringLiteral("id")).toString(), revision.value(QStringLiteral("id")).toString());
	QVERIFY(!listed.value(QStringLiteral("claim")).isNull());
	Reply download;
	{
		QEventLoop loop;
		a.downloadArtifact(QUrl(current.value(QStringLiteral("download_url")).toString()),
		                   current.value(QStringLiteral("sha256")).toString(),
		                   current.value(QStringLiteral("size_bytes")).toInteger(),
		                   dir.filePath(QStringLiteral("downloaded.omap")),
		                   [&](const QString&, const Error& error) {
			                   download.error = error;
			                   loop.quit();
		                   });
		QTimer::singleShot(30000, &loop, &QEventLoop::quit);
		loop.exec();
	}
	QVERIFY2(!download.error, qPrintable(download.error.message));

	// A working file based on an older revision cannot be published.
	auto const bytes3 = omap("three");
	auto const path3 = writeFile(dir, QStringLiteral("three.omap"), bytes3);
	auto const wf_after = conditional([&](auto handler) { a.workingFile(map_id, {}, handler); });
	auto const wf_after_id = wf_after.json.value(QStringLiteral("working_file")).toObject().value(QStringLiteral("id")).toString();
	auto const upload3 = call([&](auto handler) {
		// base_revision_id empty: this work started before revision 1.
		a.uploadWorkingFile(map_id, path3, wf_after_id, {}, sha256(bytes3), QStringLiteral("test"), newKey(), handler);
	});
	QVERIFY2(!upload3.error, qPrintable(upload3.error.message));
	auto const wf3 = upload3.json.value(QStringLiteral("working_file")).toObject();
	if (wf3.value(QStringLiteral("base_revision_id")).toString().isEmpty())
	{
		auto const stale_publish = call([&](auto handler) {
			a.publish(map_id, wf3.value(QStringLiteral("id")).toString(), {}, {}, false, newKey(), handler);
		});
		QCOMPARE(stale_publish.error.code, QStringLiteral("stale_base"));
	}

	// Templates and field assets.
	auto const templates = conditional([&](auto handler) { a.templates(map_id, {}, handler); });
	QVERIFY2(!templates.error, qPrintable(templates.error.message));
	QVERIFY(templates.json.value(QStringLiteral("templates")).isArray());

	auto const gpx = QByteArrayLiteral("<?xml version=\"1.0\"?><gpx version=\"1.1\" creator=\"test\"><trk><trkseg/></trk></gpx>\n");
	auto const gpx_path = writeFile(dir, QStringLiteral("track.gpx"), gpx);
	auto const field_asset = call([&](auto handler) {
		a.uploadFieldAsset(map_id, gpx_path, sha256(gpx), gpx.size(), QStringLiteral("field_check"),
		                   {}, {}, {}, QStringLiteral("track.gpx"), newKey(), handler);
	});
	QVERIFY2(!field_asset.error, qPrintable(field_asset.error.message));
	auto const assets = call([&](auto handler) { a.listFieldAssets(map_id, handler); });
	QVERIFY2(!assets.error, qPrintable(assets.error.message));
	QCOMPARE(assets.json.value(QStringLiteral("field_assets")).toArray().size(), 1);

	// Releasing the claim lets the second mapper claim the map.
	auto const released = call([&](auto handler) { a.releaseClaim(map_id, true, handler); });
	QVERIFY2(!released.error, qPrintable(released.error.message));
	auto const b_claim = call([&](auto handler) { b.claimMap(map_id, handler); });
	QVERIFY2(!b_claim.error, qPrintable(b_claim.error.message));
	auto const b_release = call([&](auto handler) { b.releaseClaim(map_id, true, handler); });
	QVERIFY2(!b_release.error, qPrintable(b_release.error.message));
}

QTEST_GUILESS_MAIN(MapStudioLiveTest)
