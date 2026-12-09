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

#include "map_studio_sync_live_t.h"

#include <functional>
#include <memory>

#include <QtTest>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QJsonObject>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>

#include "collaboration/managed_map_workspace.h"
#include "collaboration/map_hub_api_client.h"
#include "collaboration/map_hub_credentials.h"
#include "collaboration/map_hub_sync_controller.h"
#include "core/map.h"
#include "core/map_part.h"
#include "fileformats/xml_file_format_p.h"
#include "test_config.h"

using namespace OpenOrienteering;

namespace {

using State = MapHubSyncController::State;

QJsonObject call(const std::function<void(MapHubApiClient::JsonHandler)>& start,
                 MapHubApiClient::Error* error_out = nullptr)
{
	QJsonObject result;
	bool done = false;
	QEventLoop loop;
	start([&](const QJsonObject& json, const MapHubApiClient::Error& error) {
		result = json;
		if (error_out)
			*error_out = error;
		done = true;
		loop.quit();
	});
	if (!done)
	{
		QTimer::singleShot(30000, &loop, &QEventLoop::quit);
		loop.exec();
	}
	return result;
}

QJsonObject workingFile(MapHubApiClient& client, const QString& map_id)
{
	QJsonObject result;
	QEventLoop loop;
	client.workingFile(map_id, {}, [&](const QJsonObject& json, const QString&, bool,
	                                   const MapHubApiClient::Error&) {
		result = json.value(QStringLiteral("working_file")).toObject();
		loop.quit();
	});
	QTimer::singleShot(30000, &loop, &QEventLoop::quit);
	loop.exec();
	return result;
}

QString sha(const QString& path)
{
	return MapHubApiClient::sha256ForFile(path).toLower();
}

bool exportMap(Map& map, const QString& path)
{
	XMLFileExporter exporter(path, &map, nullptr);
	return exporter.doExport();
}

/// One device: its own map in memory, its own file and its own controller.
struct Device
{
	QString path;
	std::unique_ptr<Map> map;
	quint64 revision = 1;
	MapHubSyncController controller;
	QString reloaded_from;

	bool load()
	{
		map = std::make_unique<Map>();
		XMLFileImporter importer(path, map.get(), nullptr);
		return importer.doImport();
	}

	/// What MainWindow does: configure from the record kept beside the file.
	void configure()
	{
		auto const workspace = ManagedMapWorkspace::loadForMap(path);
		controller.configure(
			workspace, map.get(), [this] { return revision; },
			[this](const QString& destination, quint64* staged, QString* error) {
				if (!exportMap(*map, destination))
				{
					if (error)
						*error = QStringLiteral("Test export failed.");
					return false;
				}
				*staged = revision;
				return true;
			});
		controller.setWorkingCopyReloader([this](const QString& snapshot) {
			reloaded_from = snapshot;
			load();
			revision = 1;
			configure();
		});
	}

	void edit(const QString& part_name)
	{
		map->getPart(0)->setName(part_name);
		++revision;
		controller.savedExplicitly();
	}

	QString partName() const { return map->getPart(0)->getName(); }
};

}  // namespace


void MapStudioSyncLiveTest::initTestCase()
{
	url = qEnvironmentVariable("MAPPER_MAP_STUDIO_TEST_URL");
	token = qEnvironmentVariable("MAPPER_MAP_STUDIO_TEST_TOKEN");
	if (url.isEmpty() || token.isEmpty())
		QSKIP("Set MAPPER_MAP_STUDIO_TEST_URL and _TOKEN to run against a Map Studio server");
	QStandardPaths::setTestModeEnabled(true);
	QVERIFY(MapHubCredentials::writeToken(url, token));
}

void MapStudioSyncLiveTest::cleanupTestCase()
{
	if (!url.isEmpty())
		MapHubCredentials::removeToken(url);
}

void MapStudioSyncLiveTest::devicesFollowEachOther()
{
	QTemporaryDir dir;
	QVERIFY(dir.isValid());
	// Both devices live in this process and share one handoff folder, which
	// is safe because snapshots are named by their hash.
	qputenv("MAPPER_MAP_HUB_SYNC_ROOT", dir.filePath(QStringLiteral("sync")).toUtf8());
	qputenv("MAPPER_MANAGED_WORKSPACE_ROOT", dir.filePath(QStringLiteral("records")).toUtf8());

	MapHubApiClient api(url, token);
	auto const created = call([&](auto handler) {
		api.createMap({ { QStringLiteral("title"), QStringLiteral("Two devices %1").arg(QDateTime::currentMSecsSinceEpoch()) },
		                { QStringLiteral("scale"), 10000 },
		                { QStringLiteral("canonical_epsg"), 6596 } },
		              QUuid::createUuid().toString(QUuid::WithoutBraces), handler);
	});
	auto const map_id = created.value(QStringLiteral("map")).toObject().value(QStringLiteral("id")).toString();
	QVERIFY(!QUuid(map_id).isNull());
	MapHubApiClient::Error claim_error;
	call([&](auto handler) { api.claimMap(map_id, handler); }, &claim_error);
	QVERIFY2(!claim_error, qPrintable(claim_error.message));

	auto const source = QDir(QStringLiteral(MAPPER_TEST_SOURCE_DIR))
	                    .filePath(QStringLiteral("data/map-hub-bootstrap-source.omap"));

	ManagedMapWorkspace record;
	record.server_url = url;
	record.project_id = map_id;
	record.workspace_id = map_id;
	record.project_title = QStringLiteral("Two devices");
	record.file_protocol = ManagedMapWorkspace::map_studio_file_protocol;
	record.status = QStringLiteral("claimed");

	// The laptop starts updating and uploads the first working file.
	Device laptop;
	laptop.path = dir.filePath(QStringLiteral("laptop.omap"));
	QVERIFY(QFile::copy(source, laptop.path));
	QVERIFY(laptop.load());
	record.local_map_path = laptop.path;
	QVERIFY(ManagedMapWorkspace::save(record));
	laptop.configure();
	QTRY_COMPARE_WITH_TIMEOUT(laptop.controller.state(), State::Synced, 20000);

	// The phone continues updating: it gets the same working file.
	auto laptop_record = ManagedMapWorkspace::loadForMap(laptop.path);
	Device phone;
	phone.path = dir.filePath(QStringLiteral("phone.omap"));
	QVERIFY(QFile::copy(laptop.path, phone.path));
	QVERIFY(phone.load());
	auto phone_record = laptop_record;
	phone_record.local_map_path = phone.path;
	phone_record.client_instance_id.clear();
	QVERIFY(ManagedMapWorkspace::save(phone_record));
	phone.configure();
	QTRY_COMPARE_WITH_TIMEOUT(phone.controller.state(), State::Synced, 20000);

	// 1. An edit on the laptop reaches the open phone without a stop.
	laptop.edit(QStringLiteral("Edited on the laptop"));
	QTRY_COMPARE_WITH_TIMEOUT(laptop.controller.state(), State::Synced, 20000);
	QTRY_VERIFY_WITH_TIMEOUT(sha(laptop.path) == workingFile(api, map_id).value(QStringLiteral("sha256")).toString(), 20000);
	phone.controller.applicationBecameActive();
	QTRY_VERIFY_WITH_TIMEOUT(!phone.reloaded_from.isEmpty(), 20000);
	QCOMPARE(phone.partName(), QStringLiteral("Edited on the laptop"));
	QCOMPARE(sha(phone.path), sha(laptop.path));
	QVERIFY2(phone.controller.state() == State::Synced, qPrintable(phone.controller.stateText()));

	// 2. Field edits saved while offline, then the app closed, go up on reopen.
	phone.controller.clear();
	phone.map->getPart(0)->setName(QStringLiteral("Checked in the field"));
	QVERIFY(exportMap(*phone.map, phone.path));
	QVERIFY(phone.load());
	phone.revision = 1;
	phone.configure();
	QTRY_VERIFY_WITH_TIMEOUT(workingFile(api, map_id).value(QStringLiteral("sha256")).toString() == sha(phone.path), 20000);
	QTRY_COMPARE_WITH_TIMEOUT(phone.controller.state(), State::Synced, 20000);

	// 3. The phone's work is published; the laptop follows and continues
	//    from the new revision, so its own next publish is not refused.
	auto const published = call([&](auto handler) {
		api.publish(map_id, workingFile(api, map_id).value(QStringLiteral("id")).toString(),
		            QStringLiteral("field check"), {}, false, QUuid::createUuid().toString(QUuid::WithoutBraces), handler);
	});
	auto const revision_id = published.value(QStringLiteral("revision")).toObject().value(QStringLiteral("id")).toString();
	QVERIFY(!revision_id.isEmpty());
	laptop.reloaded_from.clear();
	laptop.controller.applicationBecameActive();
	QTRY_VERIFY_WITH_TIMEOUT(!laptop.reloaded_from.isEmpty(), 20000);
	QCOMPARE(laptop.partName(), QStringLiteral("Checked in the field"));
	QTRY_COMPARE_WITH_TIMEOUT(ManagedMapWorkspace::loadForMap(laptop.path).base_revision_id, revision_id, 20000);
	laptop.edit(QStringLiteral("Back at the desk"));
	QTRY_VERIFY_WITH_TIMEOUT(workingFile(api, map_id).value(QStringLiteral("sha256")).toString() == sha(laptop.path), 20000);
	QCOMPARE(workingFile(api, map_id).value(QStringLiteral("base_revision_id")).toString(), revision_id);
	MapHubApiClient::Error publish_error;
	call([&](auto handler) {
		api.publish(map_id, workingFile(api, map_id).value(QStringLiteral("id")).toString(),
		            QStringLiteral("desk"), {}, false, QUuid::createUuid().toString(QUuid::WithoutBraces), handler);
	}, &publish_error);
	QVERIFY2(!publish_error, qPrintable(publish_error.message));

	// 4. Both devices changed the map: the second one stops, both files kept.
	phone.controller.clear();
	phone.map->getPart(0)->setName(QStringLiteral("Phone, offline"));
	QVERIFY(exportMap(*phone.map, phone.path));
	laptop.edit(QStringLiteral("Laptop, meanwhile"));
	QTRY_VERIFY_WITH_TIMEOUT(workingFile(api, map_id).value(QStringLiteral("sha256")).toString() == sha(laptop.path), 20000);
	QVERIFY(phone.load());
	phone.revision = 1;
	phone.configure();
	QTRY_COMPARE_WITH_TIMEOUT(phone.controller.state(), State::UpstreamChanged, 20000);
	QVERIFY(phone.load());
	QCOMPARE(phone.partName(), QStringLiteral("Phone, offline"));
	QCOMPARE(workingFile(api, map_id).value(QStringLiteral("sha256")).toString(), sha(laptop.path));

	phone.controller.clear();
	laptop.controller.clear();
	call([&](auto handler) { api.releaseClaim(map_id, true, handler); });
	qunsetenv("MAPPER_MAP_HUB_SYNC_ROOT");
	qunsetenv("MAPPER_MANAGED_WORKSPACE_ROOT");
}

QTEST_MAIN(MapStudioSyncLiveTest)
