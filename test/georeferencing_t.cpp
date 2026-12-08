/*
 *    Copyright 2012-2024 Kai Pastor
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

#include "georeferencing_t.h"

#include <atomic>
#include <cmath>
#include <cstddef>
#include <thread>
#include <vector>

#include <QtMath>
#include <QtTest>
#include <QBuffer>
#include <QByteArray>
#include <QIODevice>
#include <QLineF>
#include <QPoint>
#include <QPointF>
#include <QVariant>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>

#include <geodesic.h>
#  include <proj.h>

#ifdef MAPPER_TEST_GDAL
#  include <gdal.h>
#  include <ogr_api.h>
#  include <ogr_srs_api.h>
// IWYU pragma: no_include <gdal_version.h>
#endif

#include "core/crs_template.h"
#include "core/crs_template_implementation.h"
#include "core/georeferencing.h"
#include "core/latlon.h"
#include "core/map_coord.h"
#include "fileformats/xml_file_format.h"


using namespace OpenOrienteering;


#ifndef MAPPER_COMMON_LIB
// mock stuff to satisfy link-time dependencies
int XMLFileFormat::active_version = 6;
#endif


namespace
{
	// clazy:excludeall=non-pod-global-static
	auto const epsg3857_spec = QStringLiteral("+init=epsg:3857");
	auto const epsg5514_spec = QStringLiteral("+init=epsg:5514");
	auto const gk2_spec   = QStringLiteral("+proj=tmerc +lat_0=0 +lon_0=6 +k=1.000000 +x_0=2500000 +y_0=0 +ellps=bessel +datum=potsdam +units=m +no_defs");
	auto const gk3_spec   = QStringLiteral("+proj=tmerc +lat_0=0 +lon_0=9 +k=1.000000 +x_0=3500000 +y_0=0 +ellps=bessel +datum=potsdam +units=m +no_defs");
	auto const utm32_spec = QStringLiteral("+proj=utm +zone=32 +datum=WGS84");
	
	
	/**
	 * Returns the radian value of a value given in degree or degree/minutes/seconds.
	 */
	double degFromDMS(double d, double m=0.0, double s=0.0)
	{
		return d + m/60.0 + s/3600.0;
	}
	
	
	/**
	 * Returns the geodetic distance between the given geographic coordinates.
	 * 
	 * This function uses the WGS84 ellipsoid.
	 */
	double geodeticDistance(const LatLon& first, const LatLon& second)
	{
		auto distance = 0.0;
		auto g = geod_geodesic{};
		geod_init(&g, 6378137, 1/298.257223563);  // WGS84 ellipsoid
		geod_inverse(&g, first.latitude(), first.longitude(), second.latitude(), second.longitude(),
		             &distance, nullptr, nullptr);
		return distance;
	}
	
	/**
	 * Returns the nominal east-west scale factor for "Web Mercator".
	 */
	double epsg3857ScaleX(double latitude)
	{
		constexpr auto e = 0.081819191; // WGS84 eccentricity
		auto phi = qDegreesToRadians(latitude);
		return pow(1.0 - e * e * sin(phi) * sin(phi), 0.5) / cos(phi);
	}
	
	/**
	 * Returns the nominal north-south scale factor for "Web Mercator".
	 */
	double epsg3857ScaleY(double latitude)
	{
		constexpr auto e = 0.081819191; // WGS84 eccentricity
		auto phi = qDegreesToRadians(latitude);
		return pow(1.0 - e * e * sin(phi) * sin(phi), 1.5) / (1.0 - e * e) / cos(phi);
	}
	
}  // namespace


void GeoreferencingTest::initTestCase()
{
	XMLFileFormat::active_version = 6;
	
	auto info = proj_info();
	QVERIFY(info.major == PROJ_VERSION_MAJOR);
	QVERIFY(info.minor == PROJ_VERSION_MINOR);
	
#ifdef MAPPER_TEST_GDAL
	QVERIFY(GDALCheckVersion(GDAL_VERSION_MAJOR, GDAL_VERSION_MINOR, "GeoreferencingTest") == TRUE);
#endif
}


void GeoreferencingTest::testEmptyProjectedCRS()
{
	Georeferencing new_georef;
	QCOMPARE(new_georef.getState(), Georeferencing::Local);
	QCOMPARE(new_georef.getScaleDenominator(), 1000u);
	QCOMPARE(new_georef.getCombinedScaleFactor(), 1.0);
	QCOMPARE(new_georef.getAuxiliaryScaleFactor(), 1.0);
	QCOMPARE(new_georef.getDeclination(), 0.0);
	QCOMPARE(new_georef.getGrivation(), 0.0);
	QCOMPARE(new_georef.getGrivationError(), 0.0);
	QCOMPARE(new_georef.getConvergence(), 0.0);
	QCOMPARE(new_georef.getMapRefPoint(), MapCoord(0, 0));
	QCOMPARE(new_georef.getProjectedRefPoint(), QPointF(0.0, 0.0));
}

void GeoreferencingTest::testStateChanges()
{
	Georeferencing georef;
	QCOMPARE(georef.getState(), Georeferencing::Local);
	// From local to broken
	georef.setProjectedCRS(QStringLiteral("Broken"), QStringLiteral("+init=epsg:BROKEN"));
	QCOMPARE(georef.getState(), Georeferencing::BrokenGeospatial);
	// From broken to geospatial
	georef.setProjectedCRS(QStringLiteral("UTM 32"), utm32_spec);
	QCOMPARE(georef.getState(), Georeferencing::Geospatial);
	// From geospatial to broken
	georef.setProjectedCRS(QStringLiteral("Broken"), QStringLiteral("+init=epsg:BROKEN"));
	QCOMPARE(georef.getState(), Georeferencing::BrokenGeospatial);
	// From broken to broken
	georef.setProjectedCRS(QStringLiteral("Broken"), {});
	QCOMPARE(georef.getState(), Georeferencing::BrokenGeospatial);
	// From broken to local
	georef.setLocalState();
	QCOMPARE(georef.getState(), Georeferencing::Local);
}

void GeoreferencingTest::testGridScaleFactor_data()
{
	QTest::addColumn<QString>("spec");
	QTest::addColumn<double>("lat");
	QTest::addColumn<double>("lon");
	QTest::addColumn<double>("scale_x");
	QTest::addColumn<double>("scale_y");
	
	QTest::newRow("UTM 32 central meridian")    << utm32_spec     << 50.0 << 9.0  << 0.9996 << 0.9996;
	QTest::newRow("UTM 32 180 km west of c.m.") << utm32_spec     << 50.0 << 6.48 << 1.0    << 1.0;
	QTest::newRow("EPSG 3857")                  << epsg3857_spec  << 50.0 << 6.48 << epsg3857ScaleX(50.0) << epsg3857ScaleY(50.0);
}

void GeoreferencingTest::testGridScaleFactor()
{
	QFETCH(QString, spec);
	QFETCH(double, lat);
	QFETCH(double, lon);
	QFETCH(double, scale_x);
	QFETCH(double, scale_y);
	
	Georeferencing georef;
	georef.setProjectedCRS(QString::fromLatin1(QTest::currentDataTag()), spec);
	QCOMPARE(georef.getState(), Georeferencing::Geospatial);
	
	auto const latlon = LatLon{lat, lon};
	georef.setGeographicRefPoint(latlon);
	QCOMPARE(georef.getState(), Georeferencing::Geospatial);
	
	// Verify scale_x
	auto const east = georef.getProjectedRefPoint() + QPointF{500.0, 0.0};
	auto const west = georef.getProjectedRefPoint() - QPointF{500.0, 0.0};
	auto const grid_distance_x = QLineF{east, west}.length();
	auto const geod_distance_x = geodeticDistance(georef.toGeographicCoords(west), georef.toGeographicCoords(east));
	if (std::fabs(grid_distance_x - geod_distance_x * scale_x) >= 0.001)
	{
		QVERIFY(geod_distance_x > 0.0);
		QCOMPARE(grid_distance_x / geod_distance_x, scale_x);
	}
	
	// Verify scale_y
	auto const north = georef.getProjectedRefPoint() - QPointF{0.0, 500.0};
	auto const south = georef.getProjectedRefPoint() + QPointF{0.0, 500.0};
	auto const grid_distance_y = QLineF{north, south}.length();
	auto const geod_distance_y = geodeticDistance(georef.toGeographicCoords(north), georef.toGeographicCoords(south));
	if (std::fabs(grid_distance_y - geod_distance_y * scale_y) >= 0.001)
	{
		QVERIFY(geod_distance_y > 0.0);
		QCOMPARE(grid_distance_y / geod_distance_y, scale_y);
	}
	
	// Apply the average scale factor to the georeferencing, and
	// compare geodetic distance against ground distance, based on length in map.
	auto const sw = georef.getProjectedRefPoint() - QPointF{100.0, 100.0};
	auto const ne = georef.getProjectedRefPoint() + QPointF{100.0, 100.0};
	auto const geod_distance = geodeticDistance(georef.toGeographicCoords(sw), georef.toGeographicCoords(ne));
	
	// Try the georeferencing's automatic scale factor.
	auto map_distance = QLineF{georef.toMapCoordF(sw), georef.toMapCoordF(ne)}.length();
	auto ground_distance = map_distance * georef.getScaleDenominator() / 1000;
	if (std::fabs(geod_distance - ground_distance) >= 0.001)
	{
		QCOMPARE(geod_distance, ground_distance);
	}
	
	georef.setCombinedScaleFactor((scale_x + scale_y) / 2);
	map_distance = QLineF{georef.toMapCoordF(sw), georef.toMapCoordF(ne)}.length();
	ground_distance = map_distance * georef.getScaleDenominator() / 1000;
	if (std::fabs(geod_distance - ground_distance) >= 0.001)
	{
		QCOMPARE(geod_distance, ground_distance);
	}
	
	// And again, with significant declination
	georef.setDeclination(20.0);
	map_distance = QLineF{georef.toMapCoordF(sw), georef.toMapCoordF(ne)}.length();
	ground_distance = map_distance * georef.getScaleDenominator() / 1000;
	if (std::fabs(geod_distance - ground_distance) >= 0.001)
	{
		QCOMPARE(geod_distance, ground_distance);
	}
	
	// Try setting the georeferencing's auxiliary scale factor.
	const double elevation_scale_factor = 1.1;
	georef.setAuxiliaryScaleFactor(elevation_scale_factor);
	map_distance = QLineF{georef.toMapCoordF(sw), georef.toMapCoordF(ne)}.length();
	ground_distance = map_distance * georef.getScaleDenominator() / 1000;
	if (std::fabs(geod_distance - elevation_scale_factor * ground_distance) >= 0.001)
	{
		QCOMPARE(geod_distance, elevation_scale_factor * ground_distance);
	}
	
	// See that the auxiliary scale factor is preserved when the CRS changes.
	georef.setProjectedCRS(QString::fromLatin1(QTest::currentDataTag()), utm32_spec);
	QCOMPARE(georef.getState(), Georeferencing::Geospatial);
	QCOMPARE(georef.getAuxiliaryScaleFactor(), elevation_scale_factor);
	map_distance = QLineF{georef.toMapCoordF(sw), georef.toMapCoordF(ne)}.length();
	ground_distance = map_distance * georef.getScaleDenominator() / 1000;
	if (std::fabs(geod_distance - elevation_scale_factor * ground_distance) >= 0.001)
	{
		QCOMPARE(geod_distance, elevation_scale_factor * ground_distance);
	}
	
	// The transformation between map coordinates and projected coordinates
	// must be preserved when switching from projected to local and back.
	georef.setProjectedCRS(QString::fromLatin1(QTest::currentDataTag()), spec);
	georef.setDeclination(20.0);
	auto const expected_grivation = georef.getGrivation();
	georef.setAuxiliaryScaleFactor(0.95);
	auto const expected_combined = georef.getCombinedScaleFactor();
	auto const map_coord = georef.toMapCoordF(sw);
	georef.setLocalState();
	QVERIFY(georef.getProjectedCRSSpec().isEmpty());
	// This call to setDeclination must not have side-effects.
	georef.setDeclination(georef.getDeclination());
	QCOMPARE(georef.getGrivation(), expected_grivation);
	// This call to setAuxiliaryScaleFactor must not have side-effects.
	georef.setAuxiliaryScaleFactor(georef.getAuxiliaryScaleFactor());
	QCOMPARE(georef.getCombinedScaleFactor(), expected_combined);
	if (QLineF(georef.toProjectedCoords(map_coord), sw).length() >= 0.000001)
		QCOMPARE(georef.toProjectedCoords(map_coord), sw);
	georef.setProjectedCRS(QString::fromLatin1(QTest::currentDataTag()), spec);
	QVERIFY(!georef.getProjectedCRSSpec().isEmpty());
	// This call to setDeclination must not have side-effects.
	georef.setDeclination(georef.getDeclination());
	QCOMPARE(georef.getGrivation(), expected_grivation); // setDeclination must be no-op
	// This call to setAuxiliaryScaleFactor must not have side-effects.
	georef.setAuxiliaryScaleFactor(georef.getAuxiliaryScaleFactor());
	QCOMPARE(georef.getCombinedScaleFactor(), expected_combined); // setAuxiliaryScaleFactor must be no-op
	if (QLineF(georef.toProjectedCoords(map_coord), sw).length() >= 0.000001)
		QCOMPARE(georef.toProjectedCoords(map_coord), sw);
}

void GeoreferencingTest::testCRS_data()
{
	QTest::addColumn<QString>("id");
	QTest::addColumn<QString>("spec");
	QTest::addColumn<bool>("is_geographic");
	
	QTest::newRow("ETRS89")
	        << QStringLiteral("ETRS89")
	        << QStringLiteral("+init=epsg:4258")
	        << true;
	QTest::newRow("WGS 84")
	        << QStringLiteral("WGS 84")  // not "WGS84"
	        << QStringLiteral("+init=epsg:4326")
	        << true;
	QTest::newRow("WGS 84 (G730)")
	        << QStringLiteral("EPSG:9057")
	        << QStringLiteral("+init=epsg:9057")
	        << true;
	QTest::newRow("ETRS89 / UTM zone 32N")
	        << QStringLiteral("EPSG:25832")
	        << QStringLiteral("+init=epsg:25832")
	        << false;
	QTest::newRow("NAD83(2011) / UTM zone 13N")
	        << QStringLiteral("EPSG:6342")
	        << QStringLiteral("+init=epsg:6342")
	        << false;
	QTest::newRow("WGS 84 / UTM zone 32N")
	        << QStringLiteral("EPSG:32632")
	        << QStringLiteral("+init=epsg:32632")
	        << false;
	QTest::newRow("WGS 84 / UTM zone 32N (Mapper)")
	        << utm32_spec
	        << utm32_spec
	        << false;
	QTest::newRow("latlong basic")
	        << QStringLiteral("EPSG:4326")
	        << QStringLiteral("+proj=latlong +datum=WGS84")
	        << true;
	QTest::newRow("longlat +no_defs")
	        << QStringLiteral("urn:ogc:def:crs:OGC:1.3:CRS84")
	        << QStringLiteral("+proj=longlat +datum=WGS84 +no_defs")
	        << true;
}

void GeoreferencingTest::testCRS()
{
	QFETCH(QString, id);
	QFETCH(QString, spec);
	QFETCH(bool, is_geographic);
	
	
	// Test with IDs
	{
		auto t = ProjTransform::crs(id);
		QVERIFY(t.isValid());
		QCOMPARE(t.isGeographic(), is_geographic);
		
		Georeferencing georef;
		const auto success = georef.setProjectedCRS(id, id);
		const auto error_text = georef.getErrorText().toLatin1();
		QVERIFY2(success, error_text.constData());
		QCOMPARE(georef.isGeographic(), is_geographic);
	}
	
	// Test with specs.
	{
		auto t = ProjTransform::crs(spec);
		QVERIFY(t.isValid());
		QCOMPARE(t.isGeographic(), is_geographic);
		
		Georeferencing georef;
		const auto success = georef.setProjectedCRS(id, spec);
		const auto error_text = georef.getErrorText().toLatin1();
		QVERIFY2(success, error_text.constData());
		QCOMPARE(georef.isGeographic(), is_geographic);
	}
}


void GeoreferencingTest::testCRSTemplates()
{
	auto epsg_template = CRSTemplateRegistry().find(QStringLiteral("EPSG"));
	QCOMPARE(epsg_template->parameters().size(), static_cast<std::size_t>(1));
	
	QCOMPARE(epsg_template->coordinatesName(), QStringLiteral("EPSG @code@ coordinates"));
	QCOMPARE(epsg_template->coordinatesName({ QStringLiteral("4326") }), QStringLiteral("EPSG 4326 coordinates"));
	
	Georeferencing georef;
	georef.setProjectedCRS(QStringLiteral("EPSG"), epsg_template->specificationTemplate().arg(QStringLiteral("5514")), { QStringLiteral("5514") });
	QCOMPARE(georef.getState(), Georeferencing::Geospatial);
	QCOMPARE(georef.getProjectedCoordinatesName(), QStringLiteral("EPSG 5514 coordinates"));
}


void GeoreferencingTest::testProjection_data()
{
	QTest::addColumn<QString>("proj");
	QTest::addColumn<double>("easting");
	QTest::addColumn<double>("northing");
	QTest::addColumn<double>("latitude");
	QTest::addColumn<double>("longitude");
	
	// Record name                               CRS spec      Easting      Northing     Latitude (radian)           Longitude (radian)
	// Selected from http://www.lvermgeo.rlp.de/index.php?id=5809,
	// now https://lvermgeo.rlp.de/de/service/gut-zu-wissen/arbeitet-ihr-gps-empfaenger-korrekt/
	QTest::newRow("LVermGeo RLP Koblenz UTM") << utm32_spec <<  398125.0 << 5579523.0 << degFromDMS(50, 21, 32.2) << degFromDMS( 7, 34, 4.0);
	QTest::newRow("LVermGeo RLP Koblenz GK3") << gk3_spec   << 3398159.0 << 5581315.0 << degFromDMS(50, 21, 32.2) << degFromDMS( 7, 34, 4.0);
	QTest::newRow("LVermGeo RLP Pruem UTM")   << utm32_spec <<  316464.0 << 5565150.0 << degFromDMS(50, 12, 36.1) << degFromDMS( 6, 25, 39.6);
	QTest::newRow("LVermGeo RLP Pruem GK2")   << gk2_spec   << 2530573.0 << 5563858.0 << degFromDMS(50, 12, 36.1) << degFromDMS( 6, 25, 39.6);
	QTest::newRow("LVermGeo RLP Landau UTM")  << utm32_spec <<  436705.0 << 5450182.0 << degFromDMS(49, 12,  4.2) << degFromDMS( 8,  7, 52.0);
	QTest::newRow("LVermGeo RLP Landau GK3")  << gk3_spec   << 3436755.0 << 5451923.0 << degFromDMS(49, 12,  4.2) << degFromDMS( 8,  7, 52.0);
	
	// Selected from http://geoportal.cuzk.cz/geoprohlizec/?lng=EN, source Bodová pole, layer Bod ZPBP určený v ETRS
	// http://dataz.cuzk.cz/gu.php?1=25&2=08&3=024&4=a&stamp=7oexTQLNPE8ri5SXY04ARS7vIMnJu3N2
	QTest::newRow("EPSG 5514 ČÚZK Dolní Temenice") << epsg5514_spec   << -563714.79 << -1076943.54 << degFromDMS(49, 58, 37.5577) << degFromDMS(16, 57, 35.5493);
	
	// Swiss CH1903+/LV95
	auto epsg2056_spec = QStringLiteral("+init=epsg:2056");
	// Projection centre, according to https://www.epsg-registry.org/
	QTest::newRow("EPSG 2056 Bern") << epsg2056_spec << 2600000.0 << 1200000.0 << degFromDMS(46, 57, 03.898) << degFromDMS(7, 26, 19.077);
	// Issue GH-1325
	QTest::newRow("EPSG 2056 GH-1325") << epsg2056_spec << 2643092.73 << 1150008.01 << 46.5 << 8.0;
	
	// EPSG:27700, OSGB 36
	auto epsg27700_spec = QStringLiteral("+init=epsg:27700");
	QTest::newRow("EPSG 27700 NY 06071 11978") << epsg27700_spec << 306071.0  << 511978.0 << 54.494403  << -3.4517026;
	QTest::newRow("EPSG 27700 Lake District")  << epsg27700_spec << 306074.66 << 511974.0 << 54.4943673 << -3.4516448;
	
	// latlong vs. longlat
	QTest::newRow("latlong basic") << QStringLiteral("+proj=latlong +datum=WGS84")             << -6.0 << 51.0 << 51.0 << -6.0;
	QTest::newRow("latlong +no_defs") << QStringLiteral("+proj=latlong +datum=WGS84 +no_defs") << 16.0 << 49.0 << 49.0 << 16.0;
	QTest::newRow("longlat basic") << QStringLiteral("+proj=longlat +datum=WGS84")             << -6.0  << 51.0 << 51.0 << -6.0;
	QTest::newRow("longlat +no_defs") << QStringLiteral("+proj=longlat +datum=WGS84 +no_defs") << 16.0  << 49.0 << 49.0 << 16.0;
}


void GeoreferencingTest::testProjection()
{
	const double max_dist_error = 2.2; // meter
	const double max_angl_error = 0.00005; // degrees
	
	QFETCH(QString, proj);
	
	Georeferencing georef;
	const auto proj_latin1 = proj.toLatin1();
	QVERIFY2(georef.setProjectedCRS(proj, proj), proj_latin1.constData());
	QCOMPARE(georef.getErrorText(), QString{});
	
	QFETCH(double, easting);
	QFETCH(double, northing);
	QFETCH(double, latitude);
	QFETCH(double, longitude);
	
	// geographic to projected
	LatLon lat_lon(latitude, longitude);
	bool ok;
	QPointF proj_coord = georef.toProjectedCoords(lat_lon, &ok);
	QVERIFY(ok);
	
	if (std::fabs(proj_coord.x() - easting) > max_dist_error)
		QCOMPARE(QString::number(proj_coord.x(), 'f'), QString::number(easting, 'f'));
	if (std::fabs(proj_coord.y() - northing) > max_dist_error)
		QCOMPARE(QString::number(proj_coord.y(), 'f'), QString::number(northing, 'f'));
	
	// projected to geographic
	proj_coord = QPointF(easting, northing);
	lat_lon = georef.toGeographicCoords(proj_coord, &ok);
	QVERIFY(ok);
	if (std::fabs(lat_lon.latitude() - latitude) > max_angl_error)
		QCOMPARE(QString::number(lat_lon.latitude(), 'f'), QString::number(latitude, 'f'));
	if (std::fabs(lat_lon.longitude() - longitude) > (max_angl_error * std::cos(qDegreesToRadians(latitude))))
		QCOMPARE(QString::number(lat_lon.longitude(), 'f'), QString::number(longitude, 'f'));
	
#ifdef MAPPER_TEST_GDAL
	// Cf. OgrFileExport::setupGeoreferencing
	auto* map_srs = OSRNewSpatialReference(nullptr);
	OSRSetProjCS(map_srs, "Projected map SRS");
	OSRSetWellKnownGeogCS(map_srs, "WGS84");
	auto spec = QByteArray(georef.getProjectedCRSSpec().toLatin1());
	QCOMPARE(OSRImportFromProj4(map_srs, spec.constData()), OGRERR_NONE);
	auto* geo_srs = OSRNewSpatialReference(nullptr);
	OSRSetWellKnownGeogCS(geo_srs, "WGS84");
#if GDAL_VERSION_MAJOR >= 3
	OSRSetAxisMappingStrategy(geo_srs, OAMS_TRADITIONAL_GIS_ORDER);
#endif
	
	// geographic to projected
	auto* transformation = OCTNewCoordinateTransformation(geo_srs, map_srs);
	auto* pt = OGR_G_CreateGeometry(wkbPoint);
	OGR_G_SetPoint_2D(pt, 0, longitude, latitude);
	QCOMPARE(OGR_G_Transform(pt, transformation), OGRERR_NONE);
	if (std::fabs(OGR_G_GetX(pt, 0) - easting) > max_dist_error)
		QCOMPARE(QString::number(OGR_G_GetX(pt, 0), 'f'), QString::number(easting, 'f'));
	if (std::fabs(OGR_G_GetY(pt, 0) - northing) > max_dist_error)
		QCOMPARE(QString::number(OGR_G_GetY(pt, 0), 'f'), QString::number(northing, 'f'));
	OGR_G_DestroyGeometry(pt);
	OCTDestroyCoordinateTransformation(transformation);
	
	// projected to geographic
	transformation = OCTNewCoordinateTransformation(map_srs, geo_srs);
	// Cf. OgrFileExport::addPointsToLayer
	pt = OGR_G_CreateGeometry(wkbPoint);
	OGR_G_SetPoint_2D(pt, 0, easting, northing);
	QCOMPARE(OGR_G_Transform(pt, transformation), OGRERR_NONE);
	if (std::fabs(OGR_G_GetY(pt, 0) - latitude) > max_angl_error)
		QCOMPARE(QString::number(OGR_G_GetY(pt, 0), 'f'), QString::number(latitude, 'f'));
	if (std::fabs(OGR_G_GetX(pt, 0) - longitude) > (max_angl_error * std::cos(qDegreesToRadians(latitude))))
		QCOMPARE(QString::number(OGR_G_GetX(pt, 0), 'f'), QString::number(longitude, 'f'));
	OGR_G_DestroyGeometry(pt);
	OCTDestroyCoordinateTransformation(transformation);
	
	OSRDestroySpatialReference(geo_srs);
	OSRDestroySpatialReference(map_srs);
#endif  // MAPPER_TEST_GDAL
}




namespace {
	bool finder_called;

	extern "C"
	const char* projFinderTestFakeCRS(PJ_CONTEXT* /*ctx*/, const char* name, void* /*user_data*/)
	{
		finder_called = true;
		[name]() {
			QCOMPARE(name, "fake_crs");
		}();
		return nullptr;
	}
}

void GeoreferencingTest::testProjContextSetFileFinder()
{
	finder_called = false;
	
	proj_context_set_file_finder(nullptr, &projFinderTestFakeCRS, nullptr);
	QVERIFY(!finder_called);
	
	Georeferencing fake_georef;
	fake_georef.setProjectedCRS(QStringLiteral("Fake CRS"), QStringLiteral("+init=fake_crs:123"));
	QVERIFY(finder_called);
	
	// Restore the default lookup: the fake finder must not answer the grid
	// and resource lookups of later tests on the shared default context.
	proj_context_set_file_finder(nullptr, nullptr, nullptr);
}



void GeoreferencingTest::testConcurrentProjTransforms()
{
	struct Sample
	{
		QString spec;
		QString geographic_spec;
		double epoch;
		LatLon lat_lon;
		QPointF expected;
	};
	std::vector<Sample> samples = {
	    { QStringLiteral("+init=epsg:32632"), {}, 0, LatLon{50.0, 9.0}, {} },
	    { QStringLiteral("+proj=utm +zone=33 +datum=WGS84 +units=m +no_defs"), {}, 0, LatLon{48.0, 15.0}, {} },
	    { QStringLiteral("EPSG:6596"), QStringLiteral("EPSG:9000"), 2026.9, LatLon{47.6, -122.3}, {} },
	};
	// Reference results on this (the main) thread.
	for (auto& sample : samples)
	{
		ProjTransform transform(sample.spec, sample.geographic_spec, sample.epoch);
		QVERIFY2(transform.isValid(), qPrintable(sample.spec));
		bool ok = false;
		sample.expected = transform.forward(sample.lat_lon, &ok);
		QVERIFY2(ok, qPrintable(sample.spec));
	}
	
	// Each worker builds its own transforms and uses them, concurrently
	// with the other worker. Results must equal the main thread's.
	std::atomic<int> failures { 0 };
	auto const worker = [&samples, &failures](std::size_t offset) {
		for (std::size_t i = 0; i < 30; ++i)
		{
			auto const& sample = samples[(i + offset) % samples.size()];
			ProjTransform transform(sample.spec, sample.geographic_spec, sample.epoch);
			bool ok_forward = false;
			bool ok_inverse = false;
			auto const projected = transform.forward(sample.lat_lon, &ok_forward);
			auto const lat_lon = transform.inverse(projected, &ok_inverse);
			if (!transform.isValid() || !ok_forward || !ok_inverse
			    || std::abs(projected.x() - sample.expected.x()) > 1e-6
			    || std::abs(projected.y() - sample.expected.y()) > 1e-6
			    || std::abs(lat_lon.latitude() - sample.lat_lon.latitude()) > 1e-9
			    || std::abs(lat_lon.longitude() - sample.lat_lon.longitude()) > 1e-9)
			{
				++failures;
			}
		}
	};
	std::thread first(worker, 0);
	std::thread second(worker, 1);
	first.join();
	second.join();
	QCOMPARE(failures.load(), 0);
	
	// A transform built on a worker thread stays usable after that thread
	// has ended (it keeps its context alive).
	ProjTransform orphan;
	std::thread builder([&orphan, &samples]() {
		orphan = ProjTransform(samples[0].spec, {}, 0);
	});
	builder.join();
	QVERIFY(orphan.isValid());
	bool ok = false;
	auto const projected = orphan.forward(samples[0].lat_lon, &ok);
	QVERIFY(ok);
	QVERIFY(std::abs(projected.x() - samples[0].expected.x()) < 1e-6);
	QVERIFY(std::abs(projected.y() - samples[0].expected.y()) < 1e-6);
}



void GeoreferencingTest::testGeographicOperationInfo()
{
	auto const epoch = 2026.9;
	auto const make_georef = [epoch](const QString& code, const LatLon& ref_point) {
		Georeferencing georef;
		georef.setProjectedCRS(QStringLiteral("EPSG"), QLatin1String("+init=epsg:") + code, { code });
		georef.setGeographicFrame(Georeferencing::itrf2014_frame_id, epoch);
		georef.setGeographicRefPoint(ref_point);
		return georef;
	};
	
	// NAD83(2011) / Washington North: EPSG has a time-dependent Helmert
	// transformation from ITRF2014.
	{
		auto const georef = make_georef(QStringLiteral("6596"), LatLon{47.6, -122.3});
		QCOMPARE(georef.getState(), Georeferencing::Geospatial);
		auto const info = georef.getGeographicOperation();
		QVERIFY(info.valid);
		QVERIFY2(!info.ballpark, qPrintable(info.name));
		QVERIFY(!info.name.isEmpty());
	}
	
	// ETRS89 / UTM 32N in Germany: without national realizations or grids,
	// PROJ may only have a ballpark offset from ITRF2014. Whatever the EPSG
	// database offers, the report must be self-consistent.
	{
		auto const georef = make_georef(QStringLiteral("25832"), LatLon{50.0, 9.0});
		QCOMPARE(georef.getState(), Georeferencing::Geospatial);
		auto const info = georef.getGeographicOperation();
		QVERIFY(info.valid);
		QVERIFY(!info.name.isEmpty());
		QCOMPARE(info.isImprecise(), info.ballpark || info.accuracy < 0);
		if (info.ballpark)
			QVERIFY2(info.isImprecise(), qPrintable(info.name));
	}
	
	// Local georeferencing has no operation.
	QVERIFY(!Georeferencing().getGeographicOperation().valid);
}



void GeoreferencingTest::testFrameWithoutEpoch()
{
	auto const test_point = LatLon { 47.5886, -122.232 };  // Mercer Island, WA

	Georeferencing georef;
	georef.setScaleDenominator(10000);
	QVERIFY(georef.setProjectedCRS(QStringLiteral("EPSG"), QStringLiteral("+init=epsg:6596"), { QStringLiteral("6596") }));
	georef.setGeographicFrame(Georeferencing::itrf2014_frame_id, 0);
	georef.setGeographicRefPoint(test_point);

	// Usable, not broken.
	QCOMPARE(georef.getState(), Georeferencing::Geospatial);

	// The transformation is exactly the one which a frame without epoch has
	// always used: ITRF2014 to EPSG:6596, evaluated at PROJ's reference epoch.
	auto const reference = ProjTransform(QStringLiteral("EPSG:6596"), QStringLiteral("EPSG:9000"), 0);
	QVERIFY(reference.isValid());
	auto const verify_unchanged = [&reference, &test_point](const Georeferencing& actual) {
		bool ok_expected = false;
		bool ok_actual = false;
		auto const expected = reference.forward(test_point, &ok_expected);
		auto const projected = actual.toProjectedCoords(test_point, &ok_actual);
		QVERIFY(ok_expected);
		QVERIFY(ok_actual);
		// Bit for bit, not fuzzy.
		QVERIFY2(projected.x() == expected.x(), QByteArray::number(projected.x() - expected.x(), 'g', 3).constData());
		QVERIFY2(projected.y() == expected.y(), QByteArray::number(projected.y() - expected.y(), 'g', 3).constData());

		auto const probe = QPointF { expected.x() + 123.4, expected.y() - 56.7 };
		auto const expected_inverse = reference.inverse(probe, &ok_expected);
		auto const actual_inverse = actual.toGeographicCoords(probe, &ok_actual);
		QVERIFY(ok_expected);
		QVERIFY(ok_actual);
		QVERIFY(actual_inverse.latitude() == expected_inverse.latitude());
		QVERIFY(actual_inverse.longitude() == expected_inverse.longitude());
	};
	verify_unchanged(georef);

	// The note appears, naming the frame.
	QVERIFY(georef.isCoordinateEpochUnknown());
	QVERIFY(georef.coordinateEpochNote().contains(Georeferencing::itrf2014_frame_id));

	// The same for a georeferencing loaded from a file which stores the frame
	// without epoch.
	QBuffer buffer;
	QVERIFY(buffer.open(QIODevice::ReadWrite));
	{
		QXmlStreamWriter xml { &buffer };
		xml.writeStartDocument();
		georef.save(xml);
		xml.writeEndDocument();
	}
	QVERIFY(buffer.data().contains("frame=\"ITRF2014\""));
	QVERIFY(!buffer.data().contains("epoch="));
	QVERIFY(buffer.seek(0));
	Georeferencing loaded_georef;
	{
		QXmlStreamReader xml { &buffer };
		QVERIFY(xml.readNextStartElement());
		loaded_georef.load(xml, false);
	}
	QCOMPARE(loaded_georef.getState(), Georeferencing::Geospatial);
	QCOMPARE(loaded_georef.getGeographicFrame(), Georeferencing::itrf2014_frame_id);
	QCOMPARE(loaded_georef.getCoordinateEpoch(), 0.0);
	verify_unchanged(loaded_georef);
	QVERIFY(loaded_georef.isCoordinateEpochUnknown());
	QVERIFY(!loaded_georef.coordinateEpochNote().isEmpty());

	// With an epoch, there is no note.
	georef.setGeographicFrame(Georeferencing::itrf2014_frame_id, 2026.245);
	QCOMPARE(georef.getState(), Georeferencing::Geospatial);
	QVERIFY(!georef.isCoordinateEpochUnknown());
	QVERIFY(georef.coordinateEpochNote().isEmpty());

	// Never in the legacy WGS84 mode, even for a dynamic projected CRS.
	georef.setGeographicFrame({}, 0);
	QVERIFY(!georef.isCoordinateEpochUnknown());
	QVERIFY(georef.coordinateEpochNote().isEmpty());
	Georeferencing legacy_dynamic;
	legacy_dynamic.setProjectedCRS(QStringLiteral("PROJ.4"), QStringLiteral("EPSG:9989"));  // ITRF2020
	QVERIFY(!legacy_dynamic.isCoordinateEpochUnknown());

#if PROJ_VERSION_MAJOR > 9 || (PROJ_VERSION_MAJOR == 9 && PROJ_VERSION_MINOR >= 9)
	QVERIFY(ProjTransform::crs(QStringLiteral("EPSG:9000")).isDynamicCrs());
	QVERIFY(!ProjTransform::crs(QStringLiteral("EPSG:6596")).isDynamicCrs());
	QVERIFY(!ProjTransform::crs(Georeferencing::geographic_crs_spec).isDynamicCrs());
#endif
}



void GeoreferencingTest::testEnhancedCrsWithLegacyTemplate()
{
	// As from OGR: a PROJ.4 string which drops the NAD83(2011) datum, and
	// the lossless WKT2. They are about 1.3 m apart from WGS84.
	auto const proj4 = QStringLiteral("+proj=lcc +lat_0=47 +lon_0=-120.833333333333 +lat_1=48.7333333333333 +lat_2=47.5"
	                                  " +x_0=500000 +y_0=0 +ellps=GRS80 +towgs84=0,0,0,0,0,0,0 +units=m +no_defs");
	auto const wkt = ProjTransform::compactWkt(QStringLiteral("EPSG:6596"));
	QVERIFY(!wkt.isEmpty());
	
	Georeferencing map_georef;
	map_georef.setScaleDenominator(10000);
	QVERIFY(map_georef.setProjectedCRS(QStringLiteral("PROJ.4"), proj4, {}, wkt));
	map_georef.setProjectedRefPoint({389716.25, 67759.9});
	QCOMPARE(map_georef.getEnhancedCRSSpec(), wkt);
	
	// A template which took the map's (legacy) spec, as template_image does.
	Georeferencing template_georef;
	template_georef.setScaleDenominator(5000);
	QVERIFY(template_georef.setProjectedCRS({}, map_georef.getProjectedCRSSpec()));
	template_georef.setProjectedRefPoint({389700.0, 67750.0});
	QVERIFY(template_georef.getEnhancedCRSSpec().isEmpty());
	
	auto const template_coords = MapCoordF { 12.5, -7.25 };
	auto const expected = map_georef.toMapCoordF(template_georef.toProjectedCoords(template_coords));
	bool ok = false;
	auto const actual = map_georef.toMapCoordF(&template_georef, template_coords, &ok);
	QVERIFY(ok);
	QVERIFY2((actual - expected).length() < 1e-9, QByteArray::number((actual - expected).length(), 'g', 3).constData());
	// And in the other direction.
	auto const back = template_georef.toMapCoordF(&map_georef, actual, &ok);
	QVERIFY(ok);
	QVERIFY((back - template_coords).length() < 1e-9);
}



void GeoreferencingTest::testGridCompensationFactors_data()
{
	QTest::addColumn<QString>("spec");
	QTest::addColumn<double>("latitude");
	QTest::addColumn<double>("longitude");
	
	QTest::newRow("UTM 32N") << QStringLiteral("+proj=utm +zone=32 +datum=WGS84 +units=m +no_defs") << 50.0 << 7.0;
	QTest::newRow("UTM 56S") << QStringLiteral("+proj=utm +zone=56 +south +datum=WGS84 +units=m +no_defs") << -33.857 << 151.215;
	QTest::newRow("EPSG:6596") << QStringLiteral("+init=epsg:6596") << 47.6 << -122.3;
	QTest::newRow("EPSG:2285 (US feet)") << QStringLiteral("+init=epsg:2285") << 47.6 << -122.3;
}

void GeoreferencingTest::testGridCompensationFactors()
{
	QFETCH(QString, spec);
	QFETCH(double, latitude);
	QFETCH(double, longitude);
	
	Georeferencing georef;
	QVERIFY(georef.setProjectedCRS(QStringLiteral("PROJ.4"), spec));
	georef.setGeographicRefPoint({latitude, longitude});
	QCOMPARE(georef.getState(), Georeferencing::Geospatial);
	
	// The finite differences method which proj_factors replaced: 1 km
	// baselines on the ellipsoid, through Mapper's full transformation.
	auto const local = ProjTransform(QStringLiteral("+proj=sterea +lat_0=%1 +lon_0=%2 +ellps=WGS84 +units=m")
	                                 .arg(latitude, 0, 'f').arg(longitude, 0, 'f'));
	QVERIFY(local.isValid());
	auto const delta = 1000.0;
	auto const projected = [&](double x, double y) {
		bool ok_local = false;
		bool ok = false;
		auto const lat_lon = local.inverse({x, y}, &ok_local);
		auto const result = georef.toProjectedCoords(lat_lon, &ok);
		return (ok_local && ok) ? result : QPointF{qQNaN(), qQNaN()};
	};
	auto const east = projected(delta/2, 0);
	auto const west = projected(-delta/2, 0);
	auto const north = projected(0, delta/2);
	auto const south = projected(0, -delta/2);
	auto const d_northing_dy = (north.y() - south.y()) / delta;
	auto const d_easting_dy = (north.x() - south.x()) / delta;
	auto const d_northing_dx = (east.y() - west.y()) / delta;
	auto const d_easting_dx = (east.x() - west.x()) / delta;
	auto const numeric_convergence = qRadiansToDegrees(std::atan2(d_northing_dx - d_easting_dy, d_easting_dx + d_northing_dy));
	auto const numeric_scale = std::sqrt(d_easting_dx*d_northing_dy - d_northing_dx*d_easting_dy);
	QVERIFY(std::isfinite(numeric_convergence));
	QVERIFY(std::isfinite(numeric_scale));
	
	// Away from the central meridian, so the sign of the convergence matters.
	QVERIFY(std::abs(numeric_convergence) > 0.1);
	QVERIFY2(std::abs(georef.getConvergence() - numeric_convergence) < 1e-5,
	         qPrintable(QString::number(georef.getConvergence() - numeric_convergence, 'g', 3)));
	// Relative: the scale is in CRS units per metre (3.28 for US feet).
	QVERIFY2(std::abs(georef.getGridScaleFactor() / numeric_scale - 1) < 1e-6,
	         qPrintable(QString::number(georef.getGridScaleFactor() / numeric_scale - 1, 'g', 3)));
}



void GeoreferencingTest::testUTMZoneCalculation_data()
{
	// https://en.wikipedia.org/wiki/Universal_Transverse_Mercator_coordinate_system
	QTest::addColumn<double>("latitude");
	QTest::addColumn<double>("longitude");
	QTest::addColumn<QString>("zone");
	
	QTest::newRow("Tuebingen") << degFromDMS(48, 31, 0) << degFromDMS( 9, 3, 0) << QStringLiteral("32 N");
	QTest::newRow("Anchorage") << 61.217 << -149.885 << QStringLiteral("06 N");
	QTest::newRow("Sydney") << -33.857 << 151.215 << QStringLiteral("56 S");
	// South Norway: Zone 32 is extended 3° further west
	QTest::newRow("South Norway") << 59.3068 << 4.871 << QStringLiteral("32 N");
	// Svalbard: zones 32, 34 and 36 are not used, while zones 31 (9° wide), 33 (12° wide), 35 (12° wide), and 37 (9° wide) 
	// are extended to cover the gaps
	QTest::newRow("Svalbard1") << 72.0 << 3.0 << QStringLiteral("31 N");
	QTest::newRow("Svalbard2") << 72.0 << 8.99 << QStringLiteral("31 N");
	QTest::newRow("Svalbard3") << 72.0 << 9.0 << QStringLiteral("33 N");
	QTest::newRow("Svalbard4") << 72.0 << 20.99 << QStringLiteral("33 N");
	QTest::newRow("Svalbard5") << 72.0 << 21.0 << QStringLiteral("35 N");
	QTest::newRow("Svalbard6") << 72.0 << 32.99 << QStringLiteral("35 N");
	QTest::newRow("Svalbard7") << 72.0 << 33.0 << QStringLiteral("37 N");
	QTest::newRow("Svalbard8") << 72.0 << 39.0 << QStringLiteral("37 N");
}

void GeoreferencingTest::testGeographicFrame()
{
	// NAD83(2011) / Washington North (meters), as produced by the EPSG CRS template.
	auto const epsg_id = QStringLiteral("EPSG");
	auto const wa_north_spec = QStringLiteral("+init=epsg:6596");
	auto const wa_north_params = std::vector<QString>{ QStringLiteral("6596") };
	// EarthScope NTRIP streams: ITRF2014, NOTA coordinate epoch 2026-03-30.
	auto const itrf_epoch = 2026.245;
	auto const test_point = LatLon { 47.5886, -122.232 };  // Mercer Island, WA

	Georeferencing legacy_georef;
	QVERIFY(legacy_georef.setProjectedCRS(epsg_id, wa_north_spec, wa_north_params));
	QCOMPARE(legacy_georef.getState(), Georeferencing::Geospatial);
	QVERIFY(legacy_georef.getGeographicFrame().isEmpty());

	bool ok = false;
	auto const legacy_projected = legacy_georef.toProjectedCoords(test_point, &ok);
	QVERIFY(ok);

	Georeferencing itrf_georef;
	QVERIFY(itrf_georef.setProjectedCRS(epsg_id, wa_north_spec, wa_north_params));
	itrf_georef.setGeographicFrame(Georeferencing::itrf2014_frame_id, itrf_epoch);
	QCOMPARE(itrf_georef.getState(), Georeferencing::Geospatial);
	QCOMPARE(itrf_georef.getGeographicFrame(), Georeferencing::itrf2014_frame_id);
	QCOMPARE(itrf_georef.getCoordinateEpoch(), itrf_epoch);

	auto const itrf_projected = itrf_georef.toProjectedCoords(test_point, &ok);
	QVERIFY(ok);
	// Ground truth from cs2cs (PROJ 9.8.1), i.e. the EPSG time-dependent
	// Helmert transformation "ITRF2014 to NAD83(2011) (1)" evaluated at the
	// coordinate epoch: EPSG:9000 -> EPSG:6596 at 2026.245.
	QVERIFY2(std::fabs(itrf_projected.x() - 394805.8635) < 0.05, QByteArray::number(itrf_projected.x(), 'f', 4).constData());
	QVERIFY2(std::fabs(itrf_projected.y() - 66397.4514) < 0.05, QByteArray::number(itrf_projected.y(), 'f', 4).constData());

	// The legacy WGS84 ensemble interpretation must not resolve to the same
	// operation: depending on the PROJ database it yields a null datum shift
	// or a third-party fixed-epoch variant, decimeters to meters away.
	auto const shift = QLineF { legacy_projected, itrf_projected }.length();
	QVERIFY2(shift > 0.2 && shift < 2.5, QByteArray::number(shift).constData());

	// The inverse transformation must round-trip.
	auto const round_trip = itrf_georef.toGeographicCoords(itrf_projected, &ok);
	QVERIFY(ok);
	QVERIFY(std::fabs(round_trip.latitude() - test_point.latitude()) < 1e-9);
	QVERIFY(std::fabs(round_trip.longitude() - test_point.longitude()) < 1e-9);

	// The transformation must be sensitive to the coordinate epoch:
	// plate motion accumulates a decimeter-scale difference over 16 years.
	Georeferencing itrf_2010_georef;
	QVERIFY(itrf_2010_georef.setProjectedCRS(epsg_id, wa_north_spec, wa_north_params));
	itrf_2010_georef.setGeographicFrame(Georeferencing::itrf2014_frame_id, 2010.0);
	auto const itrf_2010_projected = itrf_2010_georef.toProjectedCoords(test_point, &ok);
	QVERIFY(ok);
	auto const epoch_shift = QLineF { itrf_projected, itrf_2010_projected }.length();
	QVERIFY2(epoch_shift > 0.05 && epoch_shift < 1.0, QByteArray::number(epoch_shift).constData());

	// Copying must preserve frame, epoch, and transformation.
	Georeferencing copied_georef { itrf_georef };
	QCOMPARE(copied_georef.getGeographicFrame(), Georeferencing::itrf2014_frame_id);
	QCOMPARE(copied_georef.getCoordinateEpoch(), itrf_epoch);
	auto const copied_projected = copied_georef.toProjectedCoords(test_point, &ok);
	QVERIFY(ok);
	QVERIFY(QLineF(copied_projected, itrf_projected).length() < 0.001);

	// Saving and loading must preserve frame, epoch, and transformation.
	QBuffer buffer;
	QVERIFY(buffer.open(QIODevice::ReadWrite));
	{
		QXmlStreamWriter xml { &buffer };
		xml.writeStartDocument();
		itrf_georef.save(xml);
		xml.writeEndDocument();
	}
	QVERIFY(buffer.seek(0));
	Georeferencing loaded_georef;
	{
		QXmlStreamReader xml { &buffer };
		QVERIFY(xml.readNextStartElement());
		loaded_georef.load(xml, false);
	}
	QCOMPARE(loaded_georef.getGeographicFrame(), Georeferencing::itrf2014_frame_id);
	QCOMPARE(loaded_georef.getCoordinateEpoch(), itrf_epoch);
	auto const loaded_projected = loaded_georef.toProjectedCoords(test_point, &ok);
	QVERIFY(ok);
	QVERIFY(QLineF(loaded_projected, itrf_projected).length() < 0.001);
}

void GeoreferencingTest::testEquivalentEpsgCode_data()
{
	QTest::addColumn<QString>("spec");
	QTest::addColumn<int>("epsg");
	QTest::addColumn<bool>("horizontal");

	// Equivalent definitions, apart from names (proj_identify: 70..90%)
	QTest::newRow("ESRI:102100") << QStringLiteral("ESRI:102100") << 3857 << true;
	QTest::newRow("ESRI:103000") << QStringLiteral("ESRI:103000") << 6421 << true;
	QTest::newRow("ESRI:102039") << QStringLiteral("ESRI:102039") << 5070 << true;
	QTest::newRow("EPSG:2285") << QStringLiteral("EPSG:2285") << 2285 << true;
	// WA state plane feet: the false easting differs by 0.1 mm from
	// EPSG:2285 (North) and EPSG:2286 (South) (proj_identify: 25%).
	QTest::newRow("ESRI:102748") << QStringLiteral("ESRI:102748") << 0 << true;
	QTest::newRow("ESRI:102749") << QStringLiteral("ESRI:102749") << 0 << true;
	// No EPSG counterpart
	QTest::newRow("ESRI:102003") << QStringLiteral("ESRI:102003") << 0 << true;
	// Not a horizontal CRS
	QTest::newRow("ESRI:115700") << QStringLiteral("ESRI:115700") << 0 << false;
}

void GeoreferencingTest::testEquivalentEpsgCode()
{
	QFETCH(QString, spec);
	QFETCH(int, epsg);
	QFETCH(bool, horizontal);

	QCOMPARE(ProjTransform::crs(spec).isHorizontalCrs(), horizontal);
	QCOMPARE(ProjTransform::equivalentEpsgCode(spec), epsg);
}

void GeoreferencingTest::testImageryCrsAxisOrder()
{
	auto const lat_lon = LatLon{47.5, -122.0};
	bool ok = false;

	// OGC CRS84 is normalized to EPSG:4326 by the imagery catalog. Both
	// put longitude first in imagery coordinates.
	for (auto const& spec : { QStringLiteral("EPSG:4326"), QStringLiteral("OGC:CRS84") })
	{
		ProjTransform transform(spec);
		QVERIFY2(transform.isValid(), qPrintable(spec));
		auto const point = transform.forward(lat_lon, &ok);
		QVERIFY(ok);
		QVERIFY2(qAbs(point.x() - lat_lon.longitude()) < 1e-9, qPrintable(spec));
		QVERIFY2(qAbs(point.y() - lat_lon.latitude()) < 1e-9, qPrintable(spec));
		auto const back = transform.inverse(QPointF{-122.0, 47.5}, &ok);
		QVERIFY(ok);
		QVERIFY(qAbs(back.latitude() - 47.5) < 1e-9);
		QVERIFY(qAbs(back.longitude() - -122.0) < 1e-9);
	}

	// An ESRI identity which is retained by the imagery CRS resolver:
	// easting before northing, in US survey feet. cs2cs (PROJ 9.8.1):
	// 1352043.375 184569.110. The tolerance allows for datum operations.
	ProjTransform esri(QStringLiteral("ESRI:102748"));
	QVERIFY(esri.isValid());
	auto const projected = esri.forward(lat_lon, &ok);
	QVERIFY(ok);
	QVERIFY2(qAbs(projected.x() - 1352043.375) < 10.0, qPrintable(QString::number(projected.x(), 'f', 3)));
	QVERIFY2(qAbs(projected.y() - 184569.110) < 10.0, qPrintable(QString::number(projected.y(), 'f', 3)));
}



void GeoreferencingTest::testUTMZoneCalculation()
{
	QFETCH(double, latitude);
	QFETCH(double, longitude);
	
	const auto latlon = LatLon{latitude, longitude};
	auto calculated_zone = CRSTemplates::UTMZoneParameter::calculateUTMZone(latlon);
	QVERIFY(!calculated_zone.isNull());
	
	QFETCH(QString, zone);
	QCOMPARE(calculated_zone.toString(), zone);
}



QTEST_GUILESS_MAIN(GeoreferencingTest)
