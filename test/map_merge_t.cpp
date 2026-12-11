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
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QXmlStreamReader>

#include "collaboration/map_merge.h"
#include "core/georeferencing.h"
#include "core/map.h"
#include "core/map_color.h"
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

namespace {

QString escapeXmlAttr(QString value)
{
	value.replace(QLatin1Char('&'), QStringLiteral("&amp;"));
	value.replace(QLatin1Char('<'), QStringLiteral("&lt;"));
	value.replace(QLatin1Char('>'), QStringLiteral("&gt;"));
	value.replace(QLatin1Char('"'), QStringLiteral("&quot;"));
	return value;
}

QString escapeXmlText(QString value)
{
	value.replace(QLatin1Char('&'), QStringLiteral("&amp;"));
	value.replace(QLatin1Char('<'), QStringLiteral("&lt;"));
	value.replace(QLatin1Char('>'), QStringLiteral("&gt;"));
	return value;
}

/// Re-serializes an XML fragment with reversed attribute order, pretty-printed
/// indentation, and alternating `<tag />` / `<tag></tag>` empty elements.
QString reformatElement(QXmlStreamReader& reader, int depth, int& empty_counter)
{
	const auto tag = reader.qualifiedName().toString();
	const auto indent = QString(depth * 2, QLatin1Char(' '));
	QString out = indent + QLatin1Char('<') + tag;
	const auto attrs = reader.attributes();
	for (int i = attrs.size() - 1; i >= 0; --i)
	{
		out += QLatin1Char(' ') + attrs.at(i).qualifiedName().toString()
		       + QStringLiteral("=\"") + escapeXmlAttr(attrs.at(i).value().toString())
		       + QLatin1Char('"');
	}
	QString children;
	QString text;
	bool has_children = false;
	while (!reader.atEnd())
	{
		const auto token = reader.readNext();
		if (token == QXmlStreamReader::StartElement)
		{
			has_children = true;
			children += QLatin1Char('\n') + reformatElement(reader, depth + 1, empty_counter);
		}
		else if (token == QXmlStreamReader::Characters)
		{
			if (!reader.isWhitespace())
				text += reader.text().toString();
		}
		else if (token == QXmlStreamReader::EndElement)
		{
			break;
		}
	}
	if (!has_children && text.isEmpty())
	{
		if ((empty_counter++) % 2 == 0)
			out += QStringLiteral(" />");
		else
			out += QStringLiteral("></") + tag + QLatin1Char('>');
		return out;
	}
	out += QLatin1Char('>');
	if (has_children)
		out += children + QLatin1Char('\n') + indent;
	else
		out += escapeXmlText(text);
	out += QStringLiteral("</") + tag + QLatin1Char('>');
	return out;
}

bool reformatRemoteMetadataBlocks(const QString& path)
{
	QFile file(path);
	if (!file.open(QIODevice::ReadOnly))
		return false;
	auto xml = QString::fromUtf8(file.readAll());
	file.close();

	int empty_counter = 0;
	for (const auto& tag : { QStringLiteral("georeferencing"),
	                         QStringLiteral("colors"),
	                         QStringLiteral("symbols") })
	{
		const QRegularExpression pattern(
			QStringLiteral("<%1\\b[^>]*?(?:/>|>.*?</%1>)").arg(tag),
			QRegularExpression::DotMatchesEverythingOption);
		const auto match = pattern.match(xml);
		if (!match.hasMatch())
			return false;
		QXmlStreamReader reader(match.captured(0));
		if (!reader.readNextStartElement())
			return false;
		const auto reformatted = reformatElement(reader, 1, empty_counter);
		if (reader.hasError() || reformatted == match.captured(0))
			return false;
		xml.replace(match.capturedStart(0), match.capturedLength(0), reformatted);
	}

	if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
		return false;
	return file.write(xml.toUtf8()) > 0 && file.flush();
}

}  // namespace

void MapMergeTest::ignoresHarmlessXmlFormattingDifferencesAndMergesByUuid()
{
	Versions v;
	// Give the base map a multi-attribute <georeferencing> with a <spec> element.
	{
		auto map = load(source());
		QVERIFY(map);
		auto georef = map->getGeoreferencing();
		georef.setDeclination(15.25);
		QVERIFY(georef.setProjectedCRS(
			QStringLiteral("UTM"),
			QStringLiteral("+proj=utm +zone=10 +datum=WGS84 +units=m +no_defs")));
		map->setGeoreferencing(georef);
		XMLFileExporter exporter(v.base, map.get(), nullptr);
		QVERIFY(exporter.doExport());
	}

	// 1. Disjoint UUID edits with reformatted <georeferencing>/<colors>/<symbols>.
	QVERIFY(v.edit(v.local, [](Map& map) { find(map, point_id)->move(1000, 0); }));
	QVERIFY(v.edit(v.remote, [](Map& map) { find(map, path_id)->move(0, 2000); }));
	QVERIFY(reformatRemoteMetadataBlocks(v.remote));
	auto const disjoint = v.merge();
	QVERIFY2(disjoint.outcome == Outcome::Merged, qPrintable(disjoint.reason));
	QCOMPARE(disjoint.local_changes, 1);
	QCOMPARE(disjoint.remote_changes, 1);
	{
		auto merged = load(v.merged);
		auto base = load(v.base);
		QVERIFY(merged && base);
		QCOMPARE(find(*merged, point_id)->getRawCoordinateVector().front().nativeX(),
		         find(*base, point_id)->getRawCoordinateVector().front().nativeX() + 1000);
		QCOMPARE(find(*merged, path_id)->getRawCoordinateVector().front().nativeY(),
		         find(*base, path_id)->getRawCoordinateVector().front().nativeY() + 2000);
	}

	// 2. Local symbol edit + disjoint object edits while remote differs only in XML formatting.
	QVERIFY(v.edit(v.local, [](Map& map) {
		map.getSymbol(0)->setName(QStringLiteral("Updated locally"));
		find(map, point_id)->move(1000, 0);
	}));
	QVERIFY(v.edit(v.remote, [](Map& map) { find(map, path_id)->move(0, 2000); }));
	QVERIFY(reformatRemoteMetadataBlocks(v.remote));
	auto const with_symbol_edit = v.merge();
	QVERIFY2(with_symbol_edit.outcome == Outcome::Merged, qPrintable(with_symbol_edit.reason));
	{
		auto merged = load(v.merged);
		QVERIFY(merged);
		QCOMPARE(merged->getSymbol(0)->getName(), QStringLiteral("Updated locally"));
		QVERIFY(!find(*merged, path_id)->equals(find(*load(v.base), path_id), false));
	}

	// 3. Genuine same-UUID conflict is still flagged and resolvable despite formatting differences.
	QVERIFY(v.edit(v.local, [](Map& map) { find(map, point_id)->move(1000, 0); }));
	QVERIFY(v.edit(v.remote, [](Map& map) {
		find(map, point_id)->move(0, 1000);
		find(map, path_id)->move(300, 300);
	}));
	QVERIFY(reformatRemoteMetadataBlocks(v.remote));
	auto const conflict = v.merge();
	QCOMPARE(conflict.outcome, Outcome::Conflicts);
	QCOMPARE(conflict.conflicts.size(), 1);
	QCOMPARE(conflict.conflicts.front().id, point_id);
	QCOMPARE(conflict.conflicts.front().kind, MapMergeConflict::Kind::BothChanged);
	auto const resolved = v.merge({ { point_id, MapMergeSide::Remote } });
	QVERIFY2(resolved.outcome == Outcome::Merged, qPrintable(resolved.reason));
	{
		auto merged = load(v.merged);
		auto base = load(v.base);
		QVERIFY(merged && base);
		QCOMPARE(find(*merged, point_id)->getRawCoordinateVector().front().nativeY(),
		         find(*base, point_id)->getRawCoordinateVector().front().nativeY() + 1000);
		QVERIFY(!find(*merged, path_id)->equals(find(*base, path_id), false));
	}

	// 4. Genuine georeferencing and color edits are still detected accurately.
	QVERIFY(v.edit(v.local, [](Map& map) { find(map, point_id)->move(500, 0); }));
	QVERIFY(v.edit(v.remote, [](Map& map) {
		auto georef = map.getGeoreferencing();
		georef.setScaleDenominator(5000);
		map.setGeoreferencing(georef);
	}));
	QVERIFY(reformatRemoteMetadataBlocks(v.remote));
	QCOMPARE(v.merge().outcome, Outcome::NotMergeable);

	QVERIFY(v.edit(v.local, [](Map& map) {
		map.getMapColor(0)->setName(QStringLiteral("Local Black"));
	}));
	QVERIFY(v.edit(v.remote, [](Map& map) {
		map.getMapColor(0)->setName(QStringLiteral("Remote Black"));
	}));
	QVERIFY(reformatRemoteMetadataBlocks(v.remote));
	QCOMPARE(v.merge().outcome, Outcome::NotMergeable);
}

void MapMergeTest::partMoveCombinesWithDisjointEdits()
{
	Versions v;
	const auto new_part_id = QStringLiteral("20000000-0000-4000-8000-000000000002");
	QVERIFY(v.edit(v.local, [](Map& map) { find(map, point_id)->move(1000, 0); }));
	QVERIFY(v.edit(v.remote, [&new_part_id](Map& map) {
		auto* extra = new MapPart(QStringLiteral("Web Studio edits"), &map, new_part_id);
		map.addPart(extra, std::size_t(map.getNumParts()));
		auto* origin = map.getPart(0);
		for (int i = 0; i < origin->getNumObjects(); ++i)
		{
			if (origin->getObject(i)->persistentId() == path_id)
			{
				auto* moved = origin->getObject(i)->duplicate();
				moved->move(0, 1500);
				origin->deleteObject(i);
				extra->addObject(moved);
				break;
			}
		}
	}));
	auto const result = v.merge();
	QVERIFY2(result.outcome == Outcome::Merged, qPrintable(result.reason));
	auto merged = load(v.merged);
	auto base = load(v.base);
	QVERIFY(merged && base);
	QCOMPARE(merged->getNumParts(), 2);
	QCOMPARE(merged->getPart(1)->persistentId(), new_part_id);
	QCOMPARE(merged->getPart(1)->getNumObjects(), 1);
	QCOMPARE(merged->getPart(1)->getObject(0)->persistentId(), path_id);
	QCOMPARE(find(*merged, point_id)->getRawCoordinateVector().front().nativeX(),
	         find(*base, point_id)->getRawCoordinateVector().front().nativeX() + 1000);
	QCOMPARE(find(*merged, path_id)->getRawCoordinateVector().front().nativeY(),
	         find(*base, path_id)->getRawCoordinateVector().front().nativeY() + 1500);
}

QTEST_MAIN(MapMergeTest)
