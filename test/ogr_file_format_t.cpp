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

#include <cmath>
#include <memory>

#include <QtTest>
#include <QByteArray>
#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QString>
#include <QTemporaryDir>

#include <cpl_conv.h>
#include <gdal.h>
#include <ogr_api.h>
#include <ogr_srs_api.h>

#include "global.h"
#include "mapper_resource.h"
#include "core/georeferencing.h"
#include "core/latlon.h"
#include "core/map.h"
#include "core/map_coord.h"
#include "core/map_part.h"
#include "core/objects/object.h"
#include "core/map_color.h"
#include "core/symbols/line_symbol.h"
#include "core/symbols/point_symbol.h"
#include "core/symbols/symbol.h"
#include "fileformats/file_format.h"
#include "fileformats/file_format_registry.h"
#include "fileformats/file_import_export.h"
#include "gdal/gdal_manager.h"
#include "gdal/ogr_file_format_p.h"

namespace OpenOrienteering {

namespace {

bool writeFile(const QString& path, const QByteArray& content)
{
	QFile file(path);
	return file.open(QIODevice::WriteOnly | QIODevice::Truncate)
	       && file.write(content) == content.size();
}

int linearPointCount(const char* wkt)
{
	OGRGeometryH geometry = nullptr;
	auto* text = const_cast<char*>(wkt);
	if (OGR_G_CreateFromWkt(&text, nullptr, &geometry) != OGRERR_NONE)
		return -1;
	auto* linear = OGR_G_GetLinearGeometry(geometry, 0, nullptr);
	OGR_G_DestroyGeometry(geometry);
	if (!linear)
		return -1;
	auto* line = linear;
	if (wkbFlatten(OGR_G_GetGeometryType(line)) == wkbPolygon)
		line = OGR_G_GetGeometryRef(line, 0);
	auto const count = OGR_G_GetPointCount(line);
	OGR_G_DestroyGeometry(linear);
	return count;
}

PointSymbol* addPointSymbol(Map& map, const QString& name)
{
	auto* color = new MapColor(QStringLiteral("Black"), 0);
	color->setCmyk({0, 0, 0, 1});
	color->setRgbFromCmyk();
	map.addColor(color, 0);
	auto* symbol = new PointSymbol();
	symbol->setName(name);
	symbol->setInnerColor(color);
	symbol->setInnerRadius(500);
	map.addSymbol(symbol, 0);
	return symbol;
}

bool hasWarningContaining(const Importer& importer, const QString& text)
{
	for (auto const& warning : importer.warnings())
	{
		if (warning.contains(text))
			return true;
	}
	return false;
}

}  // namespace


class OgrFileFormatTest : public QObject
{
Q_OBJECT

private slots:
	void initTestCase()
	{
		QCoreApplication::setOrganizationName(QStringLiteral("OpenOrienteering.org"));
		QCoreApplication::setApplicationName(QStringLiteral("OgrFileFormatTest"));
		// data:/gdal provides GDAL_DATA and mapper-osmconf.ini, like main().
		MapperResource::setSeachPaths();
		doStaticInitializations();
		GdalManager().configure();
	}


	void importsCurveGeometries()
	{
		QTemporaryDir dir;
		QVERIFY(dir.isValid());
		auto const path = QDir(dir.path()).filePath(QStringLiteral("curves.csv"));

		auto const* arc = "CIRCULARSTRING (0 0,10 10,20 0)";
		auto const* compound = "COMPOUNDCURVE ((-10 0,0 0),CIRCULARSTRING (0 0,10 10,20 0))";
		auto const* circle = "CURVEPOLYGON (CIRCULARSTRING (0 0,20 0,0 0))";
		QVERIFY(writeFile(path, QByteArray("WKT,name\n")
		                        + '"' + arc + "\",arc\n"
		                        + '"' + compound + "\",compound\n"
		                        + '"' + circle + "\",circle\n"));

		Map map;
		auto const* format = FileFormats.findFormat("OGR");
		QVERIFY(format);
		auto importer = format->makeImporter(path, &map, nullptr);
		QVERIFY(bool(importer));
		importer->setOption(QStringLiteral("Clip layers"), false);  // keep coordinates as read
		QVERIFY(importer->doImport());
		QVERIFY(!hasWarningContaining(*importer, QStringLiteral("unsupported geometry type")));

		auto const* part = map.getPart(0);
		QCOMPARE(part->getNumObjects(), 3);
		auto const expected = [&](const QString& name) {
			if (name == QLatin1String("arc"))
				return linearPointCount(arc);
			if (name == QLatin1String("compound"))
				return linearPointCount(compound);
			if (name == QLatin1String("circle"))
				return linearPointCount(circle);
			return -1;
		};
		for (int i = 0; i < part->getNumObjects(); ++i)
		{
			auto const* object = part->getObject(i)->asPath();
			QVERIFY(object);
			auto const name = object->getTag(QStringLiteral("name"));
			auto const expected_count = expected(name);
			QVERIFY2(expected_count > 3, qPrintable(name));
			auto const count = int(object->getCoordinateCount());
			if (name == QLatin1String("circle"))
			{
				// closeAllParts() may add a closing point.
				QVERIFY2(count == expected_count || count == expected_count + 1, qPrintable(QString::number(count)));
				QCOMPARE(object->getSymbol()->getType(), Symbol::Area);
			}
			else
			{
				QCOMPARE(count, expected_count);
				QCOMPARE(object->getSymbol()->getType(), Symbol::Line);
			}
		}
	}

	void importsOsmOtherTagsIndividually()
	{
		if (!GDALGetDriverByName("OSM"))
			QSKIP("GDAL OSM driver not available");
		// Only development builds find data:/gdal in the build tree. Otherwise,
		// use the staged copy in GDAL_DATA, cf. test/CMakeLists.txt.
		auto config = QByteArray(CPLGetConfigOption("OSM_CONFIG_FILE", ""));
		if (!config.endsWith("mapper-osmconf.ini"))
		{
			auto const* staged = CPLFindFile("gdal", "mapper-osmconf.ini");
			if (!staged)
				QSKIP("mapper-osmconf.ini not found");
			config = staged;
		}
		auto const previous_config = QByteArray(CPLGetConfigOption("OSM_CONFIG_FILE", ""));
		CPLSetConfigOption("OSM_CONFIG_FILE", config.constData());
		auto restore_config = qScopeGuard([previous_config] {
			CPLSetConfigOption("OSM_CONFIG_FILE", previous_config.isEmpty() ? nullptr : previous_config.constData());
		});

		QTemporaryDir dir;
		QVERIFY(dir.isValid());
		auto const path = QDir(dir.path()).filePath(QStringLiteral("tags.osm"));
		QVERIFY(writeFile(path, QByteArray(
		    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		    "<osm version=\"0.6\" generator=\"test\">\n"
		    " <bounds minlat=\"47.0\" minlon=\"8.0\" maxlat=\"47.1\" maxlon=\"8.1\"/>\n"
		    " <node id=\"1\" version=\"1\" timestamp=\"2020-01-01T00:00:00Z\" lat=\"47.05\" lon=\"8.05\">\n"
		    "  <tag k=\"amenity\" v=\"restaurant\"/>\n"
		    "  <tag k=\"name\" v=\"Test\"/>\n"
		    "  <tag k=\"cuisine\" v=\"pizza\"/>\n"
		    "  <tag k=\"description\" v=\"a &quot;quoted&quot; =&gt; value, x=&gt;y\"/>\n"
		    " </node>\n"
		    "</osm>\n")));

		Map map;
		auto const* format = FileFormats.findFormat("OGR");
		QVERIFY(format);
		auto importer = format->makeImporter(path, &map, nullptr);
		QVERIFY(bool(importer));
		importer->setOption(QStringLiteral("Clip layers"), false);
		QVERIFY(importer->doImport());

		const Object* restaurant = nullptr;
		for (int p = 0; p < map.getNumParts(); ++p)
		{
			auto const* part = map.getPart(p);
			for (int i = 0; i < part->getNumObjects(); ++i)
			{
				if (part->getObject(i)->getTag(QStringLiteral("name")) == QLatin1String("Test"))
					restaurant = part->getObject(i);
			}
		}
		QVERIFY(restaurant);
		QCOMPARE(restaurant->getTag(QStringLiteral("amenity")), QStringLiteral("restaurant"));
		QCOMPARE(restaurant->getTag(QStringLiteral("cuisine")), QStringLiteral("pizza"));
		QCOMPARE(restaurant->getTag(QStringLiteral("description")), QStringLiteral("a \"quoted\" => value, x=>y"));
		QVERIFY(!restaurant->tags().contains(QStringLiteral("other_tags")));
	}

	void importsKmlSharedStyles_data()
	{
		QTest::addColumn<QByteArray>("resolve_style");
		QTest::newRow("style table") << QByteArray("NO");
		QTest::newRow("resolved by driver") << QByteArray("YES");
	}

	void importsKmlSharedStyles()
	{
		if (!GDALGetDriverByName("LIBKML"))
			QSKIP("GDAL LIBKML driver not available");
		QFETCH(QByteArray, resolve_style);

		QTemporaryDir dir;
		QVERIFY(dir.isValid());
		auto const path = QDir(dir.path()).filePath(QStringLiteral("styles.kml"));
		QVERIFY(writeFile(path, QByteArray(
		    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		    "<kml xmlns=\"http://www.opengis.net/kml/2.2\">\n"
		    "<Document>\n"
		    " <Style id=\"red\"><LineStyle><color>ff0000ff</color><width>3</width></LineStyle></Style>\n"
		    " <Placemark>\n"
		    "  <name>styled</name>\n"
		    "  <styleUrl>#red</styleUrl>\n"
		    "  <LineString><coordinates>8.0,47.0 8.001,47.001 8.002,47.0</coordinates></LineString>\n"
		    " </Placemark>\n"
		    "</Document>\n"
		    "</kml>\n")));

		auto const previous = QByteArray(CPLGetConfigOption("LIBKML_RESOLVE_STYLE", ""));
		CPLSetConfigOption("LIBKML_RESOLVE_STYLE", resolve_style.constData());
		Map map;
		auto const* format = FileFormats.findFormat("OGR");
		QVERIFY(format);
		auto importer = format->makeImporter(path, &map, nullptr);
		QVERIFY(bool(importer));
		importer->setOption(QStringLiteral("Clip layers"), false);
		auto const imported = importer->doImport();
		CPLSetConfigOption("LIBKML_RESOLVE_STYLE", previous.isEmpty() ? nullptr : previous.constData());
		QVERIFY(imported);

		auto const* part = map.getPart(0);
		QCOMPARE(part->getNumObjects(), 1);
		auto const* symbol = part->getObject(0)->getSymbol();
		QCOMPARE(symbol->getType(), Symbol::Line);
		auto const* color = symbol->asLine()->getColor();
		QVERIFY(color);
		QColor const rgb = color->getRgb();
		QCOMPARE(rgb.red(), 255);
		QCOMPARE(rgb.green(), 0);
		QCOMPARE(rgb.blue(), 0);
	}

	void importsCodedFieldDomainLabels()
	{
		auto* driver = GDALGetDriverByName("GPKG");
		if (!driver)
			QSKIP("GDAL GPKG driver not available");

		QTemporaryDir dir;
		QVERIFY(dir.isValid());
		auto const path = QDir(dir.path()).filePath(QStringLiteral("domains.gpkg"));
		{
			auto* dataset = GDALCreate(driver, path.toUtf8().constData(), 0, 0, 0, GDT_Unknown, nullptr);
			QVERIFY(dataset);
			OGRCodedValue values[] = {
			    { const_cast<char*>("1"), const_cast<char*>("Meadow") },
			    { const_cast<char*>("2"), const_cast<char*>("Forest") },
			    { nullptr, nullptr },
			};
			auto* domain = OGR_CodedFldDomain_Create("landcover", "Land cover", OFTInteger, OFSTNone, values);
			QVERIFY(domain);
			auto const added = GDALDatasetAddFieldDomain(dataset, domain, nullptr);
			OGR_FldDomain_Destroy(domain);
			QVERIFY(added);

			auto* layer = GDALDatasetCreateLayer(dataset, "features", nullptr, wkbPoint, nullptr);
			QVERIFY(layer);
			auto* field = OGR_Fld_Create("class", OFTInteger);
			OGR_Fld_SetDomainName(field, "landcover");
			QCOMPARE(OGR_L_CreateField(layer, field, TRUE), OGRERR_NONE);
			OGR_Fld_Destroy(field);
			field = OGR_Fld_Create("plain", OFTInteger);
			QCOMPARE(OGR_L_CreateField(layer, field, TRUE), OGRERR_NONE);
			OGR_Fld_Destroy(field);

			auto* feature = OGR_F_Create(OGR_L_GetLayerDefn(layer));
			OGR_F_SetFieldInteger(feature, OGR_F_GetFieldIndex(feature, "class"), 2);
			OGR_F_SetFieldInteger(feature, OGR_F_GetFieldIndex(feature, "plain"), 2);
			auto* point = OGR_G_CreateGeometry(wkbPoint);
			OGR_G_SetPoint_2D(point, 0, 10.0, 20.0);
			OGR_F_SetGeometryDirectly(feature, point);
			auto const created = OGR_L_CreateFeature(layer, feature);
			OGR_F_Destroy(feature);
			GDALClose(dataset);
			QCOMPARE(created, OGRERR_NONE);
		}

		Map map;
		auto const* format = FileFormats.findFormat("OGR");
		QVERIFY(format);
		auto importer = format->makeImporter(path, &map, nullptr);
		QVERIFY(bool(importer));
		importer->setOption(QStringLiteral("Clip layers"), false);
		QVERIFY(importer->doImport());

		auto const* part = map.getPart(0);
		QCOMPARE(part->getNumObjects(), 1);
		auto const* object = part->getObject(0);
		QCOMPARE(object->getTag(QStringLiteral("class")), QStringLiteral("2"));
		QCOMPARE(object->getTag(QStringLiteral("class:label")), QStringLiteral("Forest"));
		QCOMPARE(object->getTag(QStringLiteral("plain")), QStringLiteral("2"));
		QVERIFY(!object->tags().contains(QStringLiteral("plain:label")));
	}

	void exportsToUtf8PathAndNames()
	{
		if (!GDALGetDriverByName("GPKG"))
			QSKIP("GDAL GPKG driver not available");

		QTemporaryDir dir;
		QVERIFY(dir.isValid());
		// Not representable in Latin-1.
		auto const base_name = QString::fromUtf8("Karte \xce\xa9 \xe5\x9c\xb0\xe5\x9b\xb3");
		auto const path = QDir(dir.path()).filePath(base_name + QStringLiteral(".gpkg"));
		auto const symbol_name = QString::fromUtf8("Punkt \xce\xa9 \xe5\x9c\xb0\xe5\x9b\xb3");

		{
			Map map;
			Georeferencing georef;
			georef.setScaleDenominator(10000);
			georef.setProjectedCRS({}, QStringLiteral("+proj=utm +zone=32 +datum=WGS84 +no_defs"));
			georef.setGeographicRefPoint({50, 9});
			map.setGeoreferencing(georef);
			auto* point = new PointObject(addPointSymbol(map, symbol_name));
			point->setPosition(MapCoord(10.0, 10.0));
			map.getPart(0)->addObject(point);

			auto const* format = FileFormats.findFormat("OGR-export-GPKG");
			QVERIFY(format);
			auto exporter = format->makeExporter(path, &map, nullptr);
			QVERIFY(bool(exporter));
			QVERIFY(exporter->doExport());
		}
		QVERIFY(QFileInfo::exists(path));

		auto* dataset = GDALOpenEx(path.toUtf8().constData(), GDAL_OF_VECTOR, nullptr, nullptr, nullptr);
		QVERIFY(dataset);
		auto* layer = GDALDatasetGetLayerByName(dataset, (base_name + QStringLiteral("_points")).toUtf8().constData());
		QString name;
		if (layer)
		{
			OGR_L_ResetReading(layer);
			if (auto* feature = OGR_L_GetNextFeature(layer))
			{
				auto const index = OGR_F_GetFieldIndex(feature, "Name");
				if (index >= 0)
					name = QString::fromUtf8(OGR_F_GetFieldAsString(feature, index));
				OGR_F_Destroy(feature);
			}
		}
		GDALClose(dataset);
		QVERIFY(layer);
		QCOMPARE(name, symbol_name);
	}

	void exportsMapWithEpsgSpec()
	{
		if (!GDALGetDriverByName("GPKG"))
			QSKIP("GDAL GPKG driver not available");

		QTemporaryDir dir;
		QVERIFY(dir.isValid());
		auto const path = QDir(dir.path()).filePath(QStringLiteral("epsg.gpkg"));

		Map map;
		Georeferencing georef;
		georef.setScaleDenominator(10000);
		georef.setProjectedCRS({}, QStringLiteral("EPSG:6596"));
		georef.setGeographicRefPoint({47.6, -122.3});
		QCOMPARE(georef.getState(), Georeferencing::Geospatial);
		map.setGeoreferencing(georef);
		auto* point = new PointObject(addPointSymbol(map, QStringLiteral("Point")));
		auto const position = MapCoord(12.5, -7.25);
		point->setPosition(position);
		map.getPart(0)->addObject(point);
		auto const expected = map.getGeoreferencing().toProjectedCoords(MapCoordF(position));

		{
			auto const* format = FileFormats.findFormat("OGR-export-GPKG");
			QVERIFY(format);
			auto exporter = format->makeExporter(path, &map, nullptr);
			QVERIFY(bool(exporter));
			QVERIFY(exporter->doExport());
			for (auto const& warning : exporter->warnings())
				QVERIFY2(!warning.contains(QStringLiteral("georeferencing")), qPrintable(warning));
		}  // closes the dataset

		auto* dataset = GDALOpenEx(path.toUtf8().constData(), GDAL_OF_VECTOR, nullptr, nullptr, nullptr);
		QVERIFY(dataset);
		QByteArray authority_code;
		double x = 0, y = 0;
		bool found = false;
		if (auto* layer = GDALDatasetGetLayerByName(dataset, "epsg_points"))
		{
			if (auto* srs = OGR_L_GetSpatialRef(layer))
				authority_code = OSRGetAuthorityCode(srs, nullptr);
			OGR_L_ResetReading(layer);
			if (auto* feature = OGR_L_GetNextFeature(layer))
			{
				if (auto* geometry = OGR_F_GetGeometryRef(feature))
				{
					x = OGR_G_GetX(geometry, 0);
					y = OGR_G_GetY(geometry, 0);
					found = true;
				}
				OGR_F_Destroy(feature);
			}
		}
		GDALClose(dataset);
		QCOMPARE(authority_code, QByteArray("6596"));
		QVERIFY(found);
		// The exported projected coordinates are Georeferencing's own.
		QVERIFY2(std::abs(x - expected.x()) < 1e-6, qPrintable(QString::number(x - expected.x())));
		QVERIFY2(std::abs(y - expected.y()) < 1e-6, qPrintable(QString::number(y - expected.y())));
	}

	void importsEnhancedCrs_data()
	{
		QTest::addColumn<QString>("spec");
		QTest::addColumn<QString>("expected_prefix");

		QTest::newRow("EPSG:6596") << QStringLiteral("EPSG:6596") << QStringLiteral("EPSG:6596");
		QTest::newRow("custom TM") << QStringLiteral("+proj=tmerc +lat_0=0 +lon_0=-121.7 +k=0.9999 +x_0=200000 +y_0=0 +ellps=GRS80 +units=m +no_defs")
		                           << QStringLiteral("PROJCRS[");
	}

	/**
	 * A map which takes its CRS from an OGR source keeps the PROJ.4 string
	 * for older versions, and gets an enhanced spec: EPSG:n if the source
	 * identifies uniquely, else WKT2.
	 */
	void importsEnhancedCrs()
	{
		if (!GDALGetDriverByName("GPKG"))
			QSKIP("GDAL GPKG driver not available");
		QFETCH(QString, spec);
		QFETCH(QString, expected_prefix);

		QTemporaryDir dir;
		QVERIFY(dir.isValid());
		auto const path = QDir(dir.path()).filePath(QStringLiteral("enhanced.gpkg"));
		{
			Map map;
			Georeferencing georef;
			georef.setScaleDenominator(10000);
			QVERIFY(georef.setProjectedCRS({}, spec));
			georef.setGeographicRefPoint({47.6, -122.3});
			QCOMPARE(georef.getState(), Georeferencing::Geospatial);
			map.setGeoreferencing(georef);
			auto* point = new PointObject(addPointSymbol(map, QStringLiteral("Point")));
			point->setPosition(MapCoord(12.5, -7.25));
			map.getPart(0)->addObject(point);
			auto const* format = FileFormats.findFormat("OGR-export-GPKG");
			QVERIFY(format);
			auto exporter = format->makeExporter(path, &map, nullptr);
			QVERIFY(bool(exporter));
			QVERIFY(exporter->doExport());
		}  // closes the dataset

		Map map;
		OgrFileImport importer(path, &map, nullptr);
		importer.setOption(QStringLiteral("Clip layers"), false);
		QVERIFY(importer.doImport());
		auto const& georef = map.getGeoreferencing();
		QCOMPARE(georef.getState(), Georeferencing::Geospatial);
		QVERIFY2(georef.getProjectedCRSSpec().startsWith(QLatin1String("+proj=")), qPrintable(georef.getProjectedCRSSpec()));
		QVERIFY2(georef.getEnhancedCRSSpec().startsWith(expected_prefix), qPrintable(georef.getEnhancedCRSSpec()));
		QVERIFY(!georef.getEnhancedCRSSpec().contains(QLatin1Char('\n')));
	}

	void gpxExportAndImportRoundTrip_data()
	{
		QTest::addColumn<QString>("spec");
		QTest::addColumn<bool>("itrf_frame");
		QTest::addColumn<QString>("enhanced_spec");  // "WKT2" for the compact WKT2 of EPSG:6596
		QTest::addColumn<double>("latitude");
		QTest::addColumn<double>("longitude");

		auto const ogr_proj4 = QStringLiteral("+proj=lcc +lat_0=47 +lon_0=-120.833333333333 +lat_1=48.7333333333333 +lat_2=47.5"
		                                      " +x_0=500000 +y_0=0 +ellps=GRS80 +towgs84=0,0,0,0,0,0,0 +units=m +no_defs");
		QTest::newRow("UTM 32N") << QStringLiteral("+proj=utm +zone=32 +datum=WGS84 +no_defs") << false << QString{} << 50.0 << 9.0;
		QTest::newRow("EPSG:6342") << QStringLiteral("+init=epsg:6342") << false << QString{} << 40.02 << -105.0;
		QTest::newRow("EPSG:6596") << QStringLiteral("+init=epsg:6596") << false << QString{} << 47.6 << -122.3;
		QTest::newRow("EPSG:6596, ITRF2014") << QStringLiteral("+init=epsg:6596") << true << QString{} << 47.6 << -122.3;
		QTest::newRow("EPSG:6596, G5 WKT2") << ogr_proj4 << false << QStringLiteral("WKT2") << 47.6 << -122.3;
	}

	/**
	 * A GPX file exported from a map returns to the same position when it is
	 * imported into that map: export and import use the same operation.
	 * 
	 * With a geographic frame or an enhanced CRS spec, that operation is
	 * Georeferencing's own: the exported lon/lat are the coordinates which
	 * Mapper shows (and which GNSS positions are converted with).
	 */
	void gpxExportAndImportRoundTrip()
	{
		if (!GDALGetDriverByName("GPX"))
			QSKIP("GDAL GPX driver not available");
		QFETCH(QString, spec);
		QFETCH(bool, itrf_frame);
		QFETCH(QString, enhanced_spec);
		QFETCH(double, latitude);
		QFETCH(double, longitude);

		QTemporaryDir dir;
		QVERIFY(dir.isValid());
		auto const path = QDir(dir.path()).filePath(QStringLiteral("roundtrip.gpx"));

		Georeferencing georef;
		georef.setScaleDenominator(10000);
		if (enhanced_spec == QLatin1String("WKT2"))
			enhanced_spec = ProjTransform::compactWkt(QStringLiteral("EPSG:6596"));
		QVERIFY(georef.setProjectedCRS(QStringLiteral("PROJ.4"), spec, {}, enhanced_spec));
		QCOMPARE(georef.getEnhancedCRSSpec(), enhanced_spec);
		if (itrf_frame)
			georef.setGeographicFrame(Georeferencing::itrf2014_frame_id, 2026.9);
		georef.setGeographicRefPoint({latitude, longitude});
		QCOMPARE(georef.getState(), Georeferencing::Geospatial);

		auto const position = MapCoord(123.456, -78.9);
		{
			Map map;
			map.setGeoreferencing(georef);
			auto* point = new PointObject(addPointSymbol(map, QStringLiteral("Point")));
			point->setPosition(position);
			map.getPart(0)->addObject(point);

			auto const* format = FileFormats.findFormat("OGR-export-GPX");
			QVERIFY(format);
			auto exporter = format->makeExporter(path, &map, nullptr);
			QVERIFY(bool(exporter));
			QVERIFY(exporter->doExport());
		}

		if (itrf_frame || !enhanced_spec.isEmpty())
		{
			// Export: GPX lon/lat are Georeferencing's own coordinates.
			bool ok = false;
			auto const expected = georef.toGeographicCoords(MapCoordF(position), &ok);
			QVERIFY(ok);
			auto* dataset = GDALOpenEx(path.toUtf8().constData(), GDAL_OF_VECTOR, nullptr, nullptr, nullptr);
			QVERIFY(dataset);
			double lon = qQNaN();
			double lat = qQNaN();
			if (auto* layer = GDALDatasetGetLayerByName(dataset, "waypoints"))
			{
				OGR_L_ResetReading(layer);
				if (auto* feature = OGR_L_GetNextFeature(layer))
				{
					if (auto* geometry = OGR_F_GetGeometryRef(feature))
					{
						lon = OGR_G_GetX(geometry, 0);
						lat = OGR_G_GetY(geometry, 0);
					}
					OGR_F_Destroy(feature);
				}
			}
			GDALClose(dataset);
			QVERIFY2(std::abs(lon - expected.longitude()) < 1e-9, qPrintable(QString::number(lon - expected.longitude(), 'g', 3)));
			QVERIFY2(std::abs(lat - expected.latitude()) < 1e-9, qPrintable(QString::number(lat - expected.latitude(), 'g', 3)));
			
			// For the record: how far GDAL's own operation (used before, and
			// still used without a frame) places the same lon/lat.
			auto wgs84 = OSRNewSpatialReference(nullptr);
			OSRSetWellKnownGeogCS(wgs84, "WGS84");
			OSRSetAxisMappingStrategy(wgs84, OAMS_TRADITIONAL_GIS_ORDER);
			auto map_srs = OSRNewSpatialReference(nullptr);
			if (OSRSetFromUserInput(map_srs, spec.toUtf8().constData()) == OGRERR_NONE)
			{
				OSRSetAxisMappingStrategy(map_srs, OAMS_TRADITIONAL_GIS_ORDER);
				if (auto* transformation = OCTNewCoordinateTransformation(wgs84, map_srs))
				{
					double x = lon;
					double y = lat;
					if (OCTTransform(transformation, 1, &x, &y, nullptr))
					{
						auto const projected = georef.toProjectedCoords(MapCoordF(position));
						qInfo("%s vs. GDAL operation: %.3f m", QTest::currentDataTag(), std::hypot(x - projected.x(), y - projected.y()));
					}
					OCTDestroyCoordinateTransformation(transformation);
				}
			}
			OSRDestroySpatialReference(map_srs);
			OSRDestroySpatialReference(wgs84);
		}

		// Within GPX text precision and 1 um map resolution.
		Map map;
		map.setGeoreferencing(georef);
		OgrFileImport importer(path, &map, nullptr);
		importer.setGeoreferencingImportEnabled(false);
		importer.setOption(QStringLiteral("Clip layers"), false);
		QVERIFY(importer.doImport());
		const PointObject* imported = nullptr;
		auto const* part = map.getCurrentPart();
		for (int i = 0; i < part->getNumObjects(); ++i)
		{
			if (part->getObject(i)->getType() == Object::Point)
				imported = part->getObject(i)->asPoint();
		}
		QVERIFY(imported);
		auto const delta = imported->getCoordF() - MapCoordF(position);
		QVERIFY2(delta.length() < 0.002, qPrintable(QString::number(delta.length(), 'g', 3)));
	}

};

}  // namespace OpenOrienteering

using OpenOrienteering::OgrFileFormatTest;

QTEST_MAIN(OgrFileFormatTest)
#include "ogr_file_format_t.moc"
