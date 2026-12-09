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

#include "map_merge_t.h"

#include <functional>
#include <memory>

#include <QtTest>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include "collaboration/map_merge.h"
#include "core/map.h"
#include "core/map_part.h"
#include "core/objects/object.h"
#include "core/symbols/symbol.h"
#include "fileformats/xml_file_format_p.h"
#include "templates/template_image.h"
#include "test_config.h"

using namespace OpenOrienteering;

namespace {

using Outcome = MapMergeResult::Outcome;

const auto point_id = QStringLiteral("30000000-0000-4000-8000-000000000001");
const auto path_id = QStringLiteral("30000000-0000-4000-8000-000000000002");
const auto text_id = QStringLiteral("30000000-0000-4000-8000-000000000003");

QString source()
{
	return QDir(QStringLiteral(MAPPER_TEST_SOURCE_DIR))
	       .filePath(QStringLiteral("data/map-hub-bootstrap-source.omap"));
}

std::unique_ptr<Map> load(const QString& path)
{
	auto map = std::make_unique<Map>();
	XMLFileImporter importer(path, map.get(), nullptr);
	if (!importer.doImport())
		return {};
	return map;
}

Object* find(Map& map, const QString& id)
{
	Object* found = nullptr;
	map.applyOnAllObjects([&](Object* object) {
		if (object->persistentId() == id)
			found = object;
	});
	return found;
}

void erase(Map& map, const QString& id)
{
	for (int p = 0; p < map.getNumParts(); ++p)
	{
		auto* part = map.getPart(std::size_t(p));
		for (int i = 0; i < part->getNumObjects(); ++i)
			if (part->getObject(i)->persistentId() == id)
				return part->deleteObject(i);
	}
}

/// Three versions of the fixture map: base, local and remote.
struct Versions
{
	QTemporaryDir dir;
	QString base, local, remote, merged;

	Versions()
	: base(dir.filePath(QStringLiteral("base.omap")))
	, local(dir.filePath(QStringLiteral("local.omap")))
	, remote(dir.filePath(QStringLiteral("remote.omap")))
	, merged(dir.filePath(QStringLiteral("merged.omap")))
	{
		// The base is what Mapper writes, as for a synced working file.
		auto map = load(source());
		XMLFileExporter exporter(base, map.get(), nullptr);
		exporter.doExport();
	}

	bool edit(const QString& path, const std::function<void(Map&)>& change)
	{
		auto map = load(base);
		if (!map)
			return false;
		change(*map);
		XMLFileExporter exporter(path, map.get(), nullptr);
		return exporter.doExport();
	}

	MapMergeResult merge(const QHash<QString, MapMergeSide>& resolutions = {})
	{
		return MapMerge::merge(base, local, remote, merged, resolutions);
	}
};

}  // namespace


void MapMergeTest::initTestCase()
{
	QVERIFY(load(source()));
	QVERIFY(find(*load(source()), point_id));
}

void MapMergeTest::combinesEditsToDifferentObjects()
{
	Versions v;
	QVERIFY(v.edit(v.local, [](Map& map) { find(map, point_id)->move(1000, 0); }));
	QVERIFY(v.edit(v.remote, [](Map& map) { find(map, path_id)->move(0, 2000); }));
	auto const result = v.merge();
	QCOMPARE(result.outcome, Outcome::Merged);
	QCOMPARE(result.local_changes, 1);
	QCOMPARE(result.remote_changes, 1);

	auto merged = load(v.merged);
	auto base = load(v.base);
	QVERIFY(merged);
	auto* point = find(*merged, point_id);
	auto* path = find(*merged, path_id);
	QVERIFY(point && path);
	QCOMPARE(point->getRawCoordinateVector().front().nativeX(),
	         find(*base, point_id)->getRawCoordinateVector().front().nativeX() + 1000);
	QCOMPARE(path->getRawCoordinateVector().front().nativeY(),
	         find(*base, path_id)->getRawCoordinateVector().front().nativeY() + 2000);
}

void MapMergeTest::combinesAdditionsAndDeletions()
{
	Versions v;
	QString added;
	QVERIFY(v.edit(v.local, [&added](Map& map) {
		auto* copy = find(map, point_id)->duplicate();
		copy->renewPersistentId();
		copy->move(5000, 5000);
		added = copy->persistentId();
		map.getPart(0)->addObject(copy);
	}));
	QVERIFY(v.edit(v.remote, [](Map& map) { erase(map, text_id); }));
	QCOMPARE(v.merge().outcome, Outcome::Merged);
	auto merged = load(v.merged);
	QVERIFY(find(*merged, added));
	QVERIFY(!find(*merged, text_id));
	QVERIFY(find(*merged, point_id));
}

void MapMergeTest::identicalEditsAreNotConflicts()
{
	Versions v;
	auto const move = [](Map& map) { find(map, point_id)->move(700, 700); };
	QVERIFY(v.edit(v.local, move));
	QVERIFY(v.edit(v.remote, move));
	QCOMPARE(v.merge().outcome, Outcome::Merged);
}

void MapMergeTest::sameObjectChangedTwiceIsAConflict()
{
	Versions v;
	QVERIFY(v.edit(v.local, [](Map& map) { find(map, point_id)->move(1000, 0); }));
	QVERIFY(v.edit(v.remote, [](Map& map) {
		find(map, point_id)->move(0, 1000);
		find(map, path_id)->move(300, 300);
	}));
	auto const first = v.merge();
	QCOMPARE(first.outcome, Outcome::Conflicts);
	QCOMPARE(first.conflicts.size(), 1);
	QCOMPARE(first.conflicts.front().id, point_id);
	QCOMPARE(first.conflicts.front().kind, MapMergeConflict::Kind::BothChanged);
	QVERIFY(!QFile::exists(v.merged));

	auto const base_x = find(*load(v.base), point_id)->getRawCoordinateVector().front().nativeX();
	QCOMPARE(v.merge({ { point_id, MapMergeSide::Local } }).outcome, Outcome::Merged);
	auto mine = load(v.merged);
	QCOMPARE(find(*mine, point_id)->getRawCoordinateVector().front().nativeX(), base_x + 1000);
	// The other device's unrelated edit is kept either way.
	QVERIFY(!find(*mine, path_id)->equals(find(*load(v.base), path_id), false));

	QCOMPARE(v.merge({ { point_id, MapMergeSide::Remote } }).outcome, Outcome::Merged);
	QCOMPARE(find(*load(v.merged), point_id)->getRawCoordinateVector().front().nativeX(), base_x);
}

void MapMergeTest::deleteAgainstEditIsAConflict()
{
	Versions v;
	QVERIFY(v.edit(v.local, [](Map& map) { erase(map, point_id); }));
	QVERIFY(v.edit(v.remote, [](Map& map) { find(map, point_id)->move(0, 1000); }));
	auto const result = v.merge();
	QCOMPARE(result.outcome, Outcome::Conflicts);
	QCOMPARE(result.conflicts.front().kind, MapMergeConflict::Kind::DeletedLocallyChangedRemotely);
	QCOMPARE(v.merge({ { point_id, MapMergeSide::Local } }).outcome, Outcome::Merged);
	QVERIFY(!find(*load(v.merged), point_id));
	QCOMPARE(v.merge({ { point_id, MapMergeSide::Remote } }).outcome, Outcome::Merged);
	QVERIFY(find(*load(v.merged), point_id));
}

void MapMergeTest::symbolChangeTravelsWithTheOtherSidesEdits()
{
	Versions v;
	QVERIFY(v.edit(v.local, [](Map& map) { map.getSymbol(0)->setName(QStringLiteral("Renamed here")); }));
	QVERIFY(v.edit(v.remote, [](Map& map) { find(map, path_id)->move(0, 2000); }));
	QCOMPARE(v.merge().outcome, Outcome::Merged);
	auto merged = load(v.merged);
	QCOMPARE(merged->getSymbol(0)->getName(), QStringLiteral("Renamed here"));
	QVERIFY(!find(*merged, path_id)->equals(find(*load(v.base), path_id), false));
}

void MapMergeTest::symbolChangesOnBothSidesAreNotMergeable()
{
	Versions v;
	QVERIFY(v.edit(v.local, [](Map& map) { map.getSymbol(0)->setName(QStringLiteral("Here")); }));
	QVERIFY(v.edit(v.remote, [](Map& map) { map.getSymbol(0)->setName(QStringLiteral("There")); }));
	QCOMPARE(v.merge().outcome, Outcome::NotMergeable);
}

void MapMergeTest::unrelatedIdentitiesAreNotMergeable()
{
	Versions v;
	QVERIFY(v.edit(v.local, [](Map& map) { find(map, point_id)->move(1000, 0); }));
	// The other copy got its own identities, as two copies of a map that
	// predates them would.
	QVERIFY(v.edit(v.remote, [](Map& map) {
		map.applyOnAllObjects([](Object* object) { object->renewPersistentId(); });
	}));
	QCOMPARE(v.merge().outcome, Outcome::NotMergeable);
}

void MapMergeTest::symbolVisibilityIsNotAChange()
{
	Versions v;
	QVERIFY(v.edit(v.local, [](Map& map) { map.getSymbol(0)->setHidden(true); }));
	QVERIFY(v.edit(v.remote, [](Map& map) { map.getSymbol(1)->setProtected(true); }));
	QCOMPARE(v.merge().outcome, Outcome::Merged);
}

void MapMergeTest::partRenameTravels()
{
	Versions v;
	// The remote side is the spine here; the rename comes from this device.
	QVERIFY(v.edit(v.local, [](Map& map) { map.getPart(0)->setName(QStringLiteral("Renamed here")); }));
	QVERIFY(v.edit(v.remote, [](Map& map) { find(map, point_id)->move(1000, 0); }));
	QCOMPARE(v.merge().outcome, Outcome::Merged);
	QCOMPARE(load(v.merged)->getPart(0)->getName(), QStringLiteral("Renamed here"));
}

void MapMergeTest::templatePathsAreEachDevicesOwn()
{
	QTemporaryDir dir;
	auto const base = dir.filePath(QStringLiteral("base.omap"));
	auto const local = dir.filePath(QStringLiteral("local.omap"));
	auto const remote = dir.filePath(QStringLiteral("remote.omap"));
	auto const merged = dir.filePath(QStringLiteral("merged.omap"));
	auto const save = [](Map& map, const QString& logical, const QString& actual) {
		QFile file(actual);
		if (!file.open(QIODevice::WriteOnly))
			return false;
		XMLFileExporter exporter(logical, &map, nullptr);
		exporter.setDevice(&file);
		return exporter.doExport();
	};
	{
		auto map = load(source());
		auto image = std::make_unique<TemplateImage>(dir.filePath(QStringLiteral("aerial.tif")), map.get());
		map->addTemplate(0, std::move(image));
		QVERIFY(save(*map, base, base));
	}
	// This device saved it where it lives; the other device elsewhere.
	auto mine = load(base);
	find(*mine, point_id)->move(1000, 0);
	QVERIFY(save(*mine, base, local));
	auto theirs = load(base);
	find(*theirs, path_id)->move(0, 1000);
	QVERIFY(save(*theirs, QStringLiteral("/elsewhere/on/the/phone/map.omap"), remote));
	auto const result = MapMerge::merge(base, local, remote, merged, {}, base);
	QCOMPARE(result.outcome, Outcome::Merged);
	QCOMPARE(load(merged)->getNumTemplates(), 1);
}

QTEST_MAIN(MapMergeTest)
