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

#include <algorithm>
#include <cmath>
#include <utility>

#include <QtTest>
#include <QByteArray>
#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QString>

#include <cpl_conv.h>
#include <ogr_srs_api.h>

#include "global.h"
#include "mapper_resource.h"
#include "gdal/gdal_manager.h"
#include "imagery/tile_matrix_set.h"

namespace OpenOrienteering {

using imagery::CrsBounds;
using imagery::TileMatrix;
using imagery::TileMatrixSet;

namespace {

/// OGC standardized rendering pixel size, in metres.
constexpr double pixel_size = 0.28e-3;

struct GdalTms
{
	TileMatrixSet set;
	CrsBounds bounding_box;  // easting/northing; invalid if absent
	bool northing_first = false;
};

/**
 * Reads a GDAL tms_*.json file (OGC TMS 1.0 or 2.0 JSON) into Mapper's
 * TileMatrixSet, applying the OGC rules: cell size from the scale
 * denominator, and corner coordinates in the CRS's own axis order.
 */
bool readGdalTms(const QByteArray& path, GdalTms& result, QString* error)
{
	QFile file(QString::fromUtf8(path));
	if (!file.open(QIODevice::ReadOnly))
		return (*error = QStringLiteral("Cannot read %1").arg(file.fileName()), false);
	auto const object = QJsonDocument::fromJson(file.readAll()).object();

	auto crs = object.value(QStringLiteral("crs")).toString();
	if (crs.isEmpty())
		crs = object.value(QStringLiteral("supportedCRS")).toString();
	static const QRegularExpression epsg_url(QStringLiteral("/EPSG/0/([0-9]+)$"));
	auto const match = epsg_url.match(crs);
	if (!match.hasMatch())
		return (*error = QStringLiteral("Not an EPSG CRS: %1").arg(crs), false);
	auto const epsg = match.captured(1).toInt();

	auto* srs = OSRNewSpatialReference(nullptr);
	auto const imported = OSRImportFromEPSG(srs, epsg) == OGRERR_NONE;
	auto const projected = imported && OSRIsProjected(srs);
	auto const meters = projected ? OSRGetLinearUnits(srs, nullptr) : 0.0;
	result.northing_first = imported && OSREPSGTreatsAsNorthingEasting(srs);
	OSRDestroySpatialReference(srs);
	if (!projected || std::abs(meters - 1.0) > 1e-12)
		return (*error = QStringLiteral("Not a metre-based projected CRS: %1").arg(crs), false);

	auto const corner = [&result](const QJsonValue& value) {
		auto const array = value.toArray();
		auto const first = array.at(0).toDouble();
		auto const second = array.at(1).toDouble();
		return result.northing_first ? QPointF{ second, first } : QPointF{ first, second };
	};

	result.set.id = object.value(QStringLiteral("identifier")).toString(object.value(QStringLiteral("id")).toString());
	result.set.crs = QStringLiteral("EPSG:%1").arg(epsg);
	auto matrices = object.value(QStringLiteral("tileMatrices")).toArray();
	if (matrices.isEmpty())
		matrices = object.value(QStringLiteral("tileMatrix")).toArray();
	for (int zoom = 0; zoom < matrices.size(); ++zoom)
	{
		auto const matrix = matrices.at(zoom).toObject();
		auto origin = matrix.value(QStringLiteral("pointOfOrigin"));
		if (origin.isUndefined())
			origin = matrix.value(QStringLiteral("topLeftCorner"));
		auto id = matrix.value(QStringLiteral("id")).toString();
		if (id.isEmpty())
			id = matrix.value(QStringLiteral("identifier")).toString();
		result.set.matrices.push_back({
			id,
			zoom,
			matrix.value(QStringLiteral("scaleDenominator")).toDouble() * pixel_size,
			corner(origin),
			QSize(matrix.value(QStringLiteral("tileWidth")).toInt(), matrix.value(QStringLiteral("tileHeight")).toInt()),
			matrix.value(QStringLiteral("matrixWidth")).toInteger(),
			matrix.value(QStringLiteral("matrixHeight")).toInteger(),
		});
	}

	auto const box = object.value(QStringLiteral("boundingBox")).toObject();
	if (!box.isEmpty())
	{
		auto const lower = corner(box.value(QStringLiteral("lowerCorner")));
		auto const upper = corner(box.value(QStringLiteral("upperCorner")));
		result.bounding_box = { lower.x(), lower.y(), upper.x(), upper.y() };
	}
	return !result.set.matrices.isEmpty()
	       || (*error = QStringLiteral("No tile matrices"), false);
}

bool near(double actual, double expected)
{
	return std::abs(actual - expected) <= 1e-9 * std::max(1.0, std::abs(expected));
}

}  // namespace


/**
 * Uses the tiling schemes which GDAL ships in GDAL_DATA as an oracle for
 * Mapper's TileMatrix / TileMatrixSet tile math.
 */
class TileMatrixSetGdalTest : public QObject
{
Q_OBJECT

private slots:
	void initTestCase()
	{
		QCoreApplication::setOrganizationName(QStringLiteral("OpenOrienteering.org"));
		QCoreApplication::setApplicationName(QStringLiteral("TileMatrixSetGdalTest"));
		// data:/gdal provides GDAL_DATA, like main().
		MapperResource::setSeachPaths();
		doStaticInitializations();
		GdalManager().configure();
	}

	void gdalTilingSchemes_data()
	{
		QTest::addColumn<QByteArray>("name");
		QTest::addColumn<int>("dyadic_levels");  // leading levels forming a quad pyramid

		// Northing-first NZTM2000 (EPSG:2193): zooms 0-7 halve the scale,
		// zoom 8 goes from 1:250000 to 1:100000.
		QTest::newRow("NZTM2000") << QByteArray("NZTM2000") << 8;
		// 1x1 at both zoom 0 and 1.
		QTest::newRow("LINZAntarticaMapTileGrid") << QByteArray("LINZAntarticaMapTileGrid") << 1;
		// 5x5, 9x9, 15x15, ...
		QTest::newRow("MapML_CBMTILE") << QByteArray("MapML_CBMTILE") << 1;
	}

	void gdalTilingSchemes()
	{
		QFETCH(QByteArray, name);
		QFETCH(int, dyadic_levels);

		auto const file_name = QByteArray("tms_") + name + ".json";
		auto const* path = CPLFindFile("gdal", file_name.constData());
		if (!path)
			QSKIP(qPrintable(QStringLiteral("%1 not found in GDAL_DATA").arg(QString::fromLatin1(file_name))));

		GdalTms tms;
		QString error;
		QVERIFY2(readGdalTms(path, tms, &error), qPrintable(error));

		for (auto const& matrix : std::as_const(tms.set.matrices))
		{
			auto const span_x = matrix.cell_size * matrix.tile_size.width();
			auto const span_y = matrix.cell_size * matrix.tile_size.height();

			// Top-left tile: starts at the origin.
			auto const first = matrix.tileBounds(0, 0);
			QVERIFY(first.isValid());
			QVERIFY(near(first.west, matrix.point_of_origin.x()));
			QVERIFY(near(first.north, matrix.point_of_origin.y()));
			QVERIFY(near(first.east - first.west, span_x));
			QVERIFY(near(first.north - first.south, span_y));

			// Bottom-right tile: ends at the matrix extent.
			auto const last = matrix.tileBounds(matrix.matrix_width - 1, matrix.matrix_height - 1);
			QVERIFY(last.isValid());
			QVERIFY(near(last.east, matrix.point_of_origin.x() + span_x * matrix.matrix_width));
			QVERIFY(near(last.south, matrix.point_of_origin.y() - span_y * matrix.matrix_height));
			QVERIFY(!matrix.tileBounds(matrix.matrix_width, 0).isValid());
			QVERIFY(!matrix.tileBounds(0, matrix.matrix_height).isValid());

			// The scheme's bounding box lies within every matrix.
			if (tms.bounding_box.isValid())
			{
				QVERIFY2(first.west <= tms.bounding_box.west && first.north >= tms.bounding_box.north,
				         qPrintable(matrix.id));
				QVERIFY2(last.east >= tms.bounding_box.east && last.south <= tms.bounding_box.south,
				         qPrintable(matrix.id));
			}
		}

		// Mapper's dyadic validation must accept exactly the leading quad
		// pyramid of the scheme.
		auto const levels = int(tms.set.matrices.size());
		QVERIFY(dyadic_levels <= levels);
		QCOMPARE(tms.set.validateDyadicTopLeft(&error), dyadic_levels == levels);
		auto pyramid = tms.set;
		pyramid.matrices.resize(dyadic_levels);
		QVERIFY2(pyramid.validateDyadicTopLeft(&error), qPrintable(error));
		for (int zoom = 0; zoom < dyadic_levels; ++zoom)
			QCOMPARE(pyramid.matrixForZoom(zoom), &pyramid.matrices.at(zoom));
		if (dyadic_levels < levels)
		{
			pyramid.matrices.push_back(tms.set.matrices.at(dyadic_levels));
			QVERIFY(!pyramid.validateDyadicTopLeft(&error));
		}
	}

};

}  // namespace OpenOrienteering

using OpenOrienteering::TileMatrixSetGdalTest;

QTEST_MAIN(TileMatrixSetGdalTest)
#include "tile_matrix_set_gdal_t.moc"
