/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 *
 *    OpenOrienteering is free software: you can redistribute it and/or modify
 *    it under the terms of the GNU General Public License as published by
 *    the Free Software Foundation, either version 3 of the License, or
 *    (at your option) any later version.
 */

#include <algorithm>
#include <atomic>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include <QtTest>
#include <QBuffer>
#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QHash>
#include <QPointF>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>

#include <cpl_conv.h>
#include <cpl_string.h>
#include <cpl_vsi.h>
#include <gdal.h>
#include <ogr_api.h>
#include <ogr_srs_api.h>

#include "global.h"
#include "core/georeferencing.h"
#include "core/map.h"
#include "core/map_color.h"
#include "core/map_coord.h"
#include "core/objects/object.h"
#include "core/symbols/line_symbol.h"
#include "core/symbols/point_symbol.h"
#include "core/symbols/symbol.h"
#include "gdal/gdal_manager.h"
#include "gdal/gdal_template.h"
#include "gdal/mapper_vsi.h"
#include "gdal/ogr_template.h"
#include "imagery/tile_network_manager.h"
#include "templates/template.h"

#include "range_http_server.h"

using OpenOrienteering::imagery::TileNetworkManager;

namespace OpenOrienteering {

namespace {

constexpr int raster_size = 1536;

/** A cloud-optimized GeoTIFF (3 bands, 256 px tiles, overviews), uncompressed. */
QByteArray makeCog(const char* name, int seed)
{
	auto* mem = GDALGetDriverByName("MEM");
	auto* cog = GDALGetDriverByName("COG");
	if (!mem || !cog)
		return {};
	auto* source = GDALCreate(mem, "", raster_size, raster_size, 3, GDT_Byte, nullptr);
	if (!source)
		return {};
	std::vector<GByte> row(raster_size);
	for (int band = 1; band <= 3; ++band)
	{
		auto* raster_band = GDALGetRasterBand(source, band);
		GDALSetRasterColorInterpretation(raster_band, GDALColorInterp(GCI_RedBand + band - 1));
		for (int y = 0; y < raster_size; ++y)
		{
			for (int x = 0; x < raster_size; ++x)
				row[std::size_t(x)] = GByte((x * 3 + y * 5 + band * 40 + seed * 17 + (x * y) % 13) % 256);
			if (GDALRasterIO(raster_band, GF_Write, 0, y, raster_size, 1, row.data(),
			                 raster_size, 1, GDT_Byte, 0, 0) >= CE_Warning)
			{
				GDALClose(source);
				return {};
			}
		}
	}
	double transform[6] = { 550000.0, 0.5, 0.0, 5250000.0, 0.0, -0.5 };
	GDALSetGeoTransform(source, transform);
	auto* srs = OSRNewSpatialReference(nullptr);
	OSRImportFromEPSG(srs, 32610);
	GDALSetSpatialRef(source, srs);
	OSRDestroySpatialReference(srs);

	char** options = nullptr;
	options = CSLSetNameValue(options, "BLOCKSIZE", "256");
	options = CSLSetNameValue(options, "COMPRESS", "NONE");
	auto const path = QByteArray(QByteArray("/vsimem/mapper_vsi_t/") + name);
	auto* copy = GDALCreateCopy(cog, path.constData(), source, FALSE, options, nullptr, nullptr);
	CSLDestroy(options);
	GDALClose(source);
	if (!copy)
		return {};
	GDALClose(copy);
	vsi_l_offset length = 0;
	auto* buffer = VSIGetMemFileBuffer(path.constData(), &length, FALSE);
	return QByteArray(reinterpret_cast<const char*>(buffer), qsizetype(length));
}

QByteArray referencePath(const char* name)
{
	return QByteArray(QByteArray("/vsimem/mapper_vsi_t/") + name);
}

constexpr int fgb_grid = 60;
constexpr double fgb_cell = 160.0;
constexpr double fgb_origin_x = 550000.0;
constexpr double fgb_origin_y = 5240000.0;
constexpr auto index_pen = "PEN(c:#D15C00,w:0.25mm)";
constexpr auto contour_pen = "PEN(c:#D15C00,w:0.14mm)";

/**
 * A FlatGeobuf file with a packed R-tree (EPSG:32610, 60 x 60 short lines on
 * a 160 m grid), styled by an OGR_STYLE field like Map Studio's. A padding
 * attribute makes it several MiB, so that a filtered read is clearly
 * smaller than the file and than the pinned 256 KiB header.
 */
QByteArray makeFlatGeobuf(const char* name)
{
	auto* driver = GDALGetDriverByName("FlatGeobuf");
	if (!driver)
		return {};
	auto const path = referencePath(name);
	auto* dataset = GDALCreate(driver, path.constData(), 0, 0, 0, GDT_Unknown, nullptr);
	if (!dataset)
		return {};
	auto* srs = OSRNewSpatialReference(nullptr);
	OSRImportFromEPSG(srs, 32610);
	auto** options = CSLSetNameValue(nullptr, "SPATIAL_INDEX", "YES");
	auto* layer = GDALDatasetCreateLayer(dataset, "contours", srs, wkbLineString, options);
	CSLDestroy(options);
	OSRDestroySpatialReference(srs);
	if (!layer)
	{
		GDALClose(dataset);
		return {};
	}
	for (auto const* field_name : { "class", "OGR_STYLE", "pad" })
	{
		auto* field = OGR_Fld_Create(field_name, OFTString);
		OGR_L_CreateField(layer, field, TRUE);
		OGR_Fld_Destroy(field);
	}
	auto* definition = OGR_L_GetLayerDefn(layer);
	for (int row = 0; row < fgb_grid; ++row)
	{
		for (int column = 0; column < fgb_grid; ++column)
		{
			auto const index = row * fgb_grid + column;
			auto const major = index % 5 == 0;
			auto* feature = OGR_F_Create(definition);
			OGR_F_SetFieldString(feature, 0, major ? "index_contour" : "contour");
			OGR_F_SetFieldString(feature, 1, major ? index_pen : contour_pen);
			OGR_F_SetFieldString(feature, 2, QByteArray(1500, char('a' + index % 26)).constData());
			auto const x = fgb_origin_x + column * fgb_cell;
			auto const y = fgb_origin_y + row * fgb_cell;
			auto* line = OGR_G_CreateGeometry(wkbLineString);
			OGR_G_AddPoint_2D(line, x + 10, y + 10);
			OGR_G_AddPoint_2D(line, x + fgb_cell - 10, y + fgb_cell / 2);
			OGR_F_SetGeometryDirectly(feature, line);
			auto const created = OGR_L_CreateFeature(layer, feature);
			OGR_F_Destroy(feature);
			if (created != OGRERR_NONE)
			{
				GDALClose(dataset);
				return {};
			}
		}
	}
	GDALClose(dataset);
	vsi_l_offset length = 0;
	auto* buffer = VSIGetMemFileBuffer(path.constData(), &length, FALSE);
	return QByteArray(reinterpret_cast<const char*>(buffer), qsizetype(length));
}

/**
 * Sets up map as a georeferenced EPSG:32610 map with one point object at
 * projected, so that OgrTemplate::remoteSpatialFilter() covers about 1 km².
 */
void setUpVectorHostMap(Map& map, QPointF projected, bool add_object = true)
{
	Georeferencing georef;
	georef.setScaleDenominator(10000);
	georef.setProjectedCRS({}, QStringLiteral("+proj=utm +zone=10 +datum=WGS84 +units=m +no_defs"));
	georef.setProjectedRefPoint({ 555000.0, 5245000.0 }, false, false);
	map.setGeoreferencing(georef);
	if (!add_object)
		return;
	auto* point = new PointObject(Map::getUndefinedPoint());
	point->setPosition(map.getGeoreferencing().toMapCoords(projected));
	map.addObject(point);
}

/** The line symbols of a loaded OgrTemplate, by width (1/1000 mm). */
QHash<int, QColor> lineSymbolColors(const OgrTemplate& vector_template)
{
	QHash<int, QColor> colors;
	auto const* template_map = vector_template.templateMap();
	for (int index = 0; template_map && index < template_map->getNumSymbols(); ++index)
	{
		auto const* symbol = template_map->getSymbol(index);
		if (symbol->getType() != Symbol::Line)
			continue;
		auto const* line = static_cast<const LineSymbol*>(symbol);
		if (line->getColor())
			colors.insert(line->getLineWidth(), static_cast<const QColor&>(*line->getColor()));
	}
	return colors;
}

TileNetworkManager::Config networkConfig(const QTemporaryDir& directory)
{
	TileNetworkManager::Config config;
	config.cache_directory = directory.filePath(QStringLiteral("cache"));
	config.disk_cache_bytes = qint64(128) << 20;
	config.max_response_bytes = qint64(8) << 20;
	config.allow_private_networks = true;
	config.max_retries = 0;
	return config;
}

GDALDatasetH openRemote(const QString& path, bool thread_safe = false)
{
	auto flags = GDAL_OF_RASTER | GDAL_OF_READONLY | GDAL_OF_VERBOSE_ERROR;
	if (thread_safe)
		flags |= GDAL_OF_THREAD_SAFE;
	return GDALOpenEx(path.toUtf8().constData(), unsigned(flags), nullptr, nullptr, nullptr);
}

/** Reads a window (all bands, pixel interleaved) into a buffer of out_size. */
QByteArray readWindow(GDALDatasetH dataset, QRect window, QSize out_size, CPLErr* error = nullptr)
{
	QByteArray buffer(out_size.width() * out_size.height() * 3, Qt::Uninitialized);
	int bands[] = { 1, 2, 3 };
	auto const result = GDALDatasetRasterIO(
		dataset, GF_Read, window.x(), window.y(), window.width(), window.height(),
		buffer.data(), out_size.width(), out_size.height(), GDT_Byte, 3, bands,
		3, out_size.width() * 3, 1);
	if (error)
		*error = result;
	return result == CE_None ? buffer : QByteArray();
}

bool onlyPath(const RangeHttpServer& server, const QString& path)
{
	for (auto const& request : server.requests())
	{
		if (request.path != path || request.method != "GET" || !request.range.startsWith("bytes="))
			return false;
	}
	return true;
}

}  // namespace


class MapperVsiTest : public QObject
{
Q_OBJECT

private:
	QTemporaryDir directory;
	std::unique_ptr<RangeHttpServer> server;
	std::unique_ptr<TileNetworkManager> network;
	QByteArray cog;
	QByteArray cog2;
	QByteArray fgb;

	QString remotePath(const QString& server_path) const
	{
		return MapperVsi::pathForUrl(server->url(server_path));
	}

private slots:
	void initTestCase()
	{
		QCoreApplication::setOrganizationName(QStringLiteral("OpenOrienteering.org"));
		QCoreApplication::setApplicationName(QStringLiteral("MapperVsiTest"));
		doStaticInitializations();
		QVERIFY(directory.isValid());
		// Bind our own manager before GdalManager would bind the application's.
		network = std::make_unique<TileNetworkManager>(networkConfig(directory));
		MapperVsi::install(*network);
		GdalManager();
		QVERIFY(MapperVsi::isBound());

		server = std::make_unique<RangeHttpServer>();
		cog = makeCog("one.tif", 1);
		cog2 = makeCog("two.tif", 2);
		QVERIFY(cog.size() > 4 * 1024 * 1024);
		QCOMPARE(cog2.size(), cog.size());
		QVERIFY(cog != cog2);
		server->setFile(QStringLiteral("/t/7/token-a/cog.tif"), cog, "\"token-a\"");
		server->setFile(QStringLiteral("/t/7/token-b/cog.tif"), cog, "\"token-b\"");
		fgb = makeFlatGeobuf("layer.fgb");
		QVERIFY(fgb.size() > 4 * 1024 * 1024);
	}

	void cleanupTestCase()
	{
		VSIRmdirRecursive("/vsimem/mapper_vsi_t");
		network.reset();
	}

	void init()
	{
		MapperVsi::install(*network);
		network->setOfflineMode(false);
		server->setHold(false);
		server->clearLog();
	}

	void pathCodecRoundTrips()
	{
		auto const url = QUrl(QStringLiteral(
			"https://maps.example.org:8443/api/v2/templates/7/abc%20d/cog.tif?x=1&y=%2F"));
		auto const path = MapperVsi::pathForUrl(url);
		QCOMPARE(path, QStringLiteral(
			"/vsimapper/https/maps.example.org:8443/api/v2/templates/7/abc%20d/cog.tif?x=1&y=%2F"));
		QVERIFY(MapperVsi::isMapperVsiPath(path));
		QCOMPARE(MapperVsi::urlForPath(path), url);
		QVERIFY(!path.contains(QLatin1String("//")));

		auto const ipv6 = QUrl(QStringLiteral("http://[::1]:8080/a.fgb"));
		QCOMPARE(MapperVsi::urlForPath(MapperVsi::pathForUrl(ipv6)), ipv6);

		QVERIFY(MapperVsi::pathForUrl(QUrl(QStringLiteral("https://u:p@example.org/a.tif"))).isEmpty());
		QVERIFY(MapperVsi::pathForUrl(QUrl(QStringLiteral("https://example.org/a.tif#f"))).isEmpty());
		QVERIFY(MapperVsi::pathForUrl(QUrl(QStringLiteral("ftp://example.org/a.tif"))).isEmpty());
		QVERIFY(!MapperVsi::urlForPath(QStringLiteral("/vsimapper/file/etc/passwd")).isValid());
		QVERIFY(!MapperVsi::urlForPath(QStringLiteral("/vsicurl/https://example.org/a.tif")).isValid());
	}

	void opensCogWithoutSidecarProbes()
	{
		auto const server_path = QStringLiteral("/t/7/token-a/cog.tif");
		auto const path = remotePath(server_path);
		auto* dataset = openRemote(path);
		QVERIFY2(dataset, CPLGetLastErrorMsg());
		QCOMPARE(GDALGetRasterXSize(dataset), raster_size);
		QCOMPARE(GDALGetRasterYSize(dataset), raster_size);
		QCOMPARE(GDALGetRasterCount(dataset), 3);
		QVERIFY(GDALGetOverviewCount(GDALGetRasterBand(dataset, 1)) >= 2);
		double transform[6] = {};
		QCOMPARE(GDALGetGeoTransform(dataset, transform), CE_None);
		QCOMPARE(transform[0], 550000.0);
		GDALClose(dataset);

		auto const requests = server->requests();
		QVERIFY(!requests.isEmpty());
		QCOMPARE(requests.front().range, QByteArray("bytes=0-262143"));
		// Only the COG itself, only range GETs: no .ovr/.aux.xml/.msk probes.
		QVERIFY(onlyPath(*server, server_path));

		// stat() knows the size of an opened file and nothing else, offline.
		VSIStatBufL stat_buffer;
		QCOMPARE(VSIStatL(path.toUtf8().constData(), &stat_buffer), 0);
		QCOMPARE(qint64(stat_buffer.st_size), qint64(cog.size()));
		server->clearLog();
		QVERIFY(VSIStatL((path + QStringLiteral(".aux.xml")).toUtf8().constData(), &stat_buffer) != 0);
		QVERIFY(server->requests().isEmpty());
	}

	void readsWindowsAndOverviewsByRange()
	{
		auto* remote = openRemote(remotePath(QStringLiteral("/t/7/token-a/cog.tif")));
		QVERIFY(remote);
		auto* reference = GDALOpen(referencePath("one.tif").constData(), GA_ReadOnly);
		QVERIFY(reference);
		server->clearLog();

		auto const window = QRect(700, 700, 64, 64);
		auto const data = readWindow(remote, window, window.size());
		QVERIFY(!data.isEmpty());
		QCOMPARE(data, readWindow(reference, window, window.size()));
		// One 256 px tile (192 KiB), not the 7 MB file.
		QVERIFY(server->bodyBytesServed() < 1024 * 1024);

		server->clearLog();
		auto const full = QRect(0, 0, raster_size, raster_size);
		auto const overview = readWindow(remote, full, { 192, 192 });
		QVERIFY(!overview.isEmpty());
		QCOMPARE(overview, readWindow(reference, full, { 192, 192 }));
		// The smallest overview follows the IFDs in a COG, so it is read
		// from the pinned 256 KiB header without any request.
		QCOMPARE(server->bodyBytesServed(), qint64(0));

		server->clearLog();
		auto const larger = readWindow(remote, full, { 384, 384 });
		QVERIFY(!larger.isEmpty());
		QCOMPARE(larger, readWindow(reference, full, { 384, 384 }));
		// Fetched by range from the 384 px overview (4 tiles, 768 KiB, part
		// of it in the header), not from full resolution (36 tiles).
		QVERIFY(server->bodyBytesServed() > 0);
		QVERIFY(server->bodyBytesServed() < cog.size() / 4);

		GDALClose(reference);
		GDALClose(remote);
	}

	void threadSafeReadersShareRequests()
	{
		auto* remote = openRemote(remotePath(QStringLiteral("/t/7/token-a/cog.tif")), true);
		QVERIFY(remote);
		auto* reference = GDALOpen(referencePath("one.tif").constData(), GA_ReadOnly);
		auto const window = QRect(1024, 256, 256, 256);
		auto const expected = readWindow(reference, window, window.size());
		GDALClose(reference);
		server->clearLog();

		std::atomic_int good { 0 };
		std::vector<std::thread> readers;
		for (int index = 0; index < 4; ++index)
		{
			readers.emplace_back([&] {
				if (readWindow(remote, window, window.size()) == expected)
					++good;
			});
		}
		for (auto& reader : readers)
			reader.join();
		QCOMPARE(good.load(), 4);
		// Each byte of the tile was requested once, however many readers.
		QVERIFY(server->bodyBytesServed() <= 2 * 256 * 256 * 3);
		GDALClose(remote);
	}

	void cancelsWaitingReads()
	{
		auto const path = remotePath(QStringLiteral("/t/7/token-a/cog.tif"));
		auto* remote = openRemote(path);
		QVERIFY(remote);
		auto const cancelled_before = MapperVsi::statistics().cancelled_waits;
		server->setHold(true);

		QElapsedTimer timer;
		timer.start();
		CPLErr error = CE_None;
		{
			MapperVsi::CancellationScope scope([&timer] { return timer.elapsed() > 300; });
			readWindow(remote, QRect(1280, 1280, 128, 128), { 128, 128 }, &error);
		}
		QVERIFY(error >= CE_Failure);
		QVERIFY(timer.elapsed() < 5000);
		QVERIFY(server->heldCount() >= 1);
		QVERIFY(MapperVsi::statistics().cancelled_waits > cancelled_before);
		server->releaseHeld();
		GDALClose(remote);

		// The abandoned fetch is gone: a later read starts afresh.
		remote = openRemote(path);
		QVERIFY(!readWindow(remote, QRect(1280, 1280, 128, 128), { 128, 128 }).isEmpty());
		GDALClose(remote);
	}

	void respectsNetworkPermissions()
	{
		QTemporaryDir private_directory;
		auto config = networkConfig(private_directory);
		config.allow_private_networks = false;
		TileNetworkManager denied(config);
		MapperVsi::install(denied);
		MapperVsi::discardMemoryState();
		QSignalSpy finished(&denied, &TileNetworkManager::finished);

		auto const path = remotePath(QStringLiteral("/t/7/token-a/cog.tif"));
		QVERIFY(!openRemote(path));
		QVERIFY(!MapperVsi::lastOpenError().isEmpty());
		QVERIFY(server->requests().isEmpty());
		// Pending-origin review is told about the blocked origin.
		QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty(), 2000);

		// Offline with nothing cached: no request either.
		QTemporaryDir offline_directory;
		TileNetworkManager offline(networkConfig(offline_directory));
		offline.setOfflineMode(true);
		MapperVsi::install(offline);
		MapperVsi::discardMemoryState();
		QVERIFY(!openRemote(path));
		QVERIFY(server->requests().isEmpty());

		// Unbound (manager gone): reads fail instead of hanging.
		{
			QTemporaryDir gone_directory;
			TileNetworkManager gone(networkConfig(gone_directory));
			MapperVsi::install(gone);
		}
		QVERIFY(!MapperVsi::isBound());
		MapperVsi::discardMemoryState();
		QVERIFY(!openRemote(path));
		MapperVsi::install(*network);
	}

	void cachesBlocksUnderUrlAndValidator()
	{
		QTemporaryDir cache_directory;
		TileNetworkManager cached(networkConfig(cache_directory));
		MapperVsi::install(cached);
		MapperVsi::discardMemoryState();
		auto const server_path = QStringLiteral("/t/9/token-a/cog.tif");
		server->setFile(server_path, cog, "\"token-a\"");
		auto const path = remotePath(server_path);
		auto const window = QRect(300, 900, 200, 100);
		auto* reference = GDALOpen(referencePath("one.tif").constData(), GA_ReadOnly);
		auto const expected = readWindow(reference, window, window.size());
		GDALClose(reference);

		auto* remote = openRemote(path);
		QVERIFY(remote);
		QCOMPARE(readWindow(remote, window, window.size()), expected);
		GDALClose(remote);

		// Offline, from the disk cache alone.
		cached.setOfflineMode(true);
		MapperVsi::discardMemoryState();
		server->clearLog();
		remote = openRemote(path);
		QVERIFY2(remote, qPrintable(MapperVsi::lastOpenError()));
		QCOMPARE(readWindow(remote, window, window.size()), expected);
		// An uncached window fails offline rather than fetching.
		QVERIFY(readWindow(remote, QRect(1400, 0, 100, 100), { 100, 100 }).isEmpty());
		GDALClose(remote);
		QVERIFY(server->requests().isEmpty());

		// Another token is another file, even with identical content.
		QVERIFY(!openRemote(remotePath(QStringLiteral("/t/7/token-b/cog.tif"))));
		QVERIFY(server->requests().isEmpty());

		// Same URL, new validator (a replaced file): old blocks are not reused.
		cached.setOfflineMode(false);
		server->setFile(server_path, cog2, "\"token-a2\"");
		MapperVsi::discardMemoryState();
		reference = GDALOpen(referencePath("two.tif").constData(), GA_ReadOnly);
		auto const expected2 = readWindow(reference, window, window.size());
		GDALClose(reference);
		QVERIFY(expected2 != expected);
		remote = openRemote(path);
		QVERIFY(remote);
		QCOMPARE(readWindow(remote, window, window.size()), expected2);
		GDALClose(remote);
		MapperVsi::discardMemoryState();
		MapperVsi::install(*network);
	}

	void detectsReplacedFileWithIfRange()
	{
		QTemporaryDir cache_directory;
		TileNetworkManager cached(networkConfig(cache_directory));
		MapperVsi::install(cached);
		MapperVsi::discardMemoryState();
		// The stable, tokenless route of Amendment 1: same URL, new ETag on
		// rebuild.
		auto const server_path = QStringLiteral("/api/v2/templates/12/cog.tif");
		server->setFile(server_path, cog, "\"v1\"");
		auto const path = remotePath(server_path);
		auto const first_window = QRect(300, 900, 200, 100);
		auto const second_window = QRect(1200, 100, 200, 100);
		auto reference = [&](const char* name, QRect window) {
			auto* dataset = GDALOpen(referencePath(name).constData(), GA_ReadOnly);
			auto const data = readWindow(dataset, window, window.size());
			GDALClose(dataset);
			return data;
		};

		server->clearLog();
		auto* remote = openRemote(path);
		QVERIFY(remote);
		QCOMPARE(readWindow(remote, first_window, first_window.size()),
		         reference("one.tif", first_window));
		auto requests = server->requests();
		QVERIFY(requests.size() >= 2);
		// The opening read is unconditional; every later range GET carries
		// the opened tag.
		QVERIFY(requests.front().if_range.isEmpty());
		for (int index = 1; index < requests.size(); ++index)
			QCOMPARE(requests.at(index).if_range, QByteArray("\"v1\""));
		// Raw bytes beyond the header, now in the block cache.
		auto* raw = VSIFOpenL(path.toUtf8().constData(), "rb");
		QVERIFY(raw);
		QByteArray bytes(1000, Qt::Uninitialized);
		QCOMPARE(VSIFSeekL(raw, 1 << 20, SEEK_SET), 0);
		QCOMPARE(VSIFReadL(bytes.data(), 1, 1000, raw), size_t(1000));
		QCOMPARE(bytes, cog.mid(1 << 20, 1000));

		// Rebuilt on the server: the next uncached read fails cleanly, and
		// so does a read of blocks which were cached for the old file.
		server->setFile(server_path, cog2, "\"v2\"");
		CPLPushErrorHandler(CPLQuietErrorHandler);
		CPLErr error = CE_None;
		QVERIFY(readWindow(remote, second_window, second_window.size(), &error).isEmpty());
		QVERIFY(error >= CE_Failure);
		QCOMPARE(VSIFSeekL(raw, 1 << 20, SEEK_SET), 0);
		QCOMPARE(VSIFReadL(bytes.data(), 1, 1000, raw), size_t(0));
		// While handles of the old file are open, opens fail too (GDAL's
		// thread-safe datasets reopen the path per thread).
		QVERIFY(!openRemote(path));
		CPLPopErrorHandler();
		VSIFCloseL(raw);
		GDALClose(remote);

		// Reopening picks up the new file: the opening read is unconditional
		// (a stale tag must never block opening the current file), and reads
		// of the new file carry its tag. Range GETs of the old handle which
		// were abandoned while already on the wire may still be logged here,
		// with the old tag, so pick the requests out by range and tag.
		server->clearLog();
		remote = openRemote(path);
		QVERIFY2(remote, qPrintable(MapperVsi::lastOpenError()));
		auto const expected2 = reference("two.tif", second_window);
		QCOMPARE(readWindow(remote, second_window, second_window.size()), expected2);
		GDALClose(remote);
		requests = server->requests();
		auto const opening = std::find_if(requests.cbegin(), requests.cend(), [](auto const& r) {
			return r.range == QByteArray("bytes=0-262143");
		});
		QVERIFY(opening != requests.cend());
		QVERIFY(opening->if_range.isEmpty());
		QVERIFY(std::any_of(requests.cbegin(), requests.cend(), [](auto const& r) {
			return r.if_range == QByteArray("\"v2\"");
		}));
		QVERIFY(std::all_of(requests.cbegin(), requests.cend(), [](auto const& r) {
			return r.range == QByteArray("bytes=0-262143")
			       || r.if_range == QByteArray("\"v1\"")
			       || r.if_range == QByteArray("\"v2\"");
		}));

		// Offline, the file opens as last seen (v2), from the disk cache.
		cached.setOfflineMode(true);
		MapperVsi::discardMemoryState();
		server->clearLog();
		remote = openRemote(path);
		QVERIFY2(remote, qPrintable(MapperVsi::lastOpenError()));
		QCOMPARE(readWindow(remote, second_window, second_window.size()), expected2);
		GDALClose(remote);
		QVERIFY(server->requests().isEmpty());

		cached.setOfflineMode(false);
		MapperVsi::discardMemoryState();
		MapperVsi::install(*network);
	}

	void gdalOwnNetworkAccessIsDisabled()
	{
		server->setFile(QStringLiteral("/plain.tif"), cog);
		auto const url = server->url(QStringLiteral("/plain.tif")).toString().toUtf8();
		server->clearLog();
		CPLPushErrorHandler(CPLQuietErrorHandler);
		for (auto const& name : QByteArrayList {
			     QByteArray("/vsicurl/") + url,
			     QByteArray("/vsicurl?url=") + url,
			     QByteArray("/vsicurl_streaming/") + url,
			     url,  // GDAL's HTTP driver
		     })
		{
			auto* dataset = GDALOpen(name.constData(), GA_ReadOnly);
			QVERIFY2(!dataset, name.constData());
		}
		char* fetched = nullptr;
		QVERIFY(!VSIIngestFile(nullptr, QByteArray(QByteArray("/vsicurl/") + url).constData(),
		                       reinterpret_cast<GByte**>(&fetched), nullptr, 1 << 20));
		CPLPopErrorHandler();
		VSIFree(fetched);
		QVERIFY(server->requests().isEmpty());
	}

	void gdalTemplateFindsLoadsAndStoresRemotePath()
	{
		auto const path = remotePath(QStringLiteral("/t/7/token-a/cog.tif"));
		Map map;
		GdalTemplate remote(path, &map);
		QCOMPARE(remote.getTemplatePath(), path);
		server->clearLog();
		QCOMPARE(remote.tryToFindTemplateFile(directory.path()), Template::FoundByAbsPath);
		QVERIFY(remote.fileExists());
		QVERIFY(server->requests().isEmpty());

		QVERIFY2(remote.loadTemplateFile(), qPrintable(remote.errorString()));
		QVERIFY(remote.isTiledSource());
		QCOMPARE(remote.getRasterPixelSize(), QSize(raster_size, raster_size));

		// Stored as is, never relativized, also with absolute paths suppressed.
		QBuffer buffer;
		buffer.open(QIODevice::ReadWrite);
		{
			QXmlStreamWriter xml(&buffer);
			auto const suppress = Template::suppressAbsolutePaths;
			Template::suppressAbsolutePaths = true;
			QDir map_dir(directory.path());
			remote.saveTemplateConfiguration(xml, true, &map_dir);
			Template::suppressAbsolutePaths = suppress;
		}
		buffer.seek(0);
		QXmlStreamReader xml(&buffer);
		QVERIFY(xml.readNextStartElement());
		QCOMPARE(xml.attributes().value(QLatin1String("path")).toString(), path);
		QCOMPARE(xml.attributes().value(QLatin1String("relpath")).toString(), path);
		QCOMPARE(xml.attributes().value(QLatin1String("type")).toString(), QStringLiteral("GdalTemplate"));
		bool open = false;
		auto loaded = Template::loadTemplateConfiguration(xml, map, open);
		QVERIFY(loaded);
		QCOMPARE(QByteArray(loaded->getTemplateType()), QByteArray("GdalTemplate"));
		QCOMPARE(loaded->getTemplatePath(), path);
		server->clearLog();
		QCOMPARE(loaded->tryToFindTemplateFile(directory.path()), Template::FoundByAbsPath);
		QVERIFY(server->requests().isEmpty());
	}

	void importsRemoteFlatGeobufNearTheMap()
	{
		// Every feature in the file, for comparison: an unfiltered read.
		server->setFile(QStringLiteral("/v/3/all/layer.fgb"), fgb, "\"all\"");
		server->clearLog();
		QCOMPARE(OgrTemplate::prefetchRemoteFeatures(
			         remotePath(QStringLiteral("/v/3/all/layer.fgb")), {}, {}, {}),
		         QString());
		auto const unfiltered_bytes = server->bodyBytesServed();
		QVERIFY(unfiltered_bytes >= fgb.size() * 9 / 10);

		auto const server_path = QStringLiteral("/v/3/vtoken/layer.fgb");
		server->setFile(server_path, fgb, "\"vtoken\"");
		auto const path = remotePath(server_path);
		Map map;
		setUpVectorHostMap(map, { 552000.0, 5242000.0 });
		auto const filter = OgrTemplate::remoteSpatialFilter(map);
		QVERIFY(filter.width() > 900 && filter.width() < 1200);

		OgrTemplate remote(path, &map);
		server->clearLog();
		QCOMPARE(remote.tryToFindTemplateFile(directory.path()), Template::FoundByAbsPath);
		QVERIFY(remote.fileExists());
		QVERIFY(server->requests().isEmpty());

		remote.setTemplateState(Template::Configuring);
		QVERIFY2(remote.setupAndLoad(nullptr, nullptr), qPrintable(remote.errorString()));
		QVERIFY(remote.isTemplateGeoreferenced());
		QVERIFY(onlyPath(*server, server_path));

		// Only the features near the map object: about 7 x 7 of 3600 cells.
		auto const objects = std::as_const(remote).templateMap()->getNumObjects();
		QVERIFY2(objects >= 25 && objects <= 120, qPrintable(QString::number(objects)));
		auto const filtered_bytes = server->bodyBytesServed();
		QVERIFY2(filtered_bytes < fgb.size() / 4,
		         qPrintable(QString::number(filtered_bytes)));
		QVERIFY(filtered_bytes < unfiltered_bytes / 2);

		// OGR_STYLE (via OGRFeature::GetStyleString()) became line symbols.
		auto const colors = lineSymbolColors(remote);
		QVERIFY(colors.contains(250));
		QVERIFY(colors.contains(140));
		QCOMPARE(colors.value(250), QColor(QStringLiteral("#D15C00")));
		QCOMPARE(colors.value(140), QColor(QStringLiteral("#D15C00")));

		// An empty map reads everything.
		Map empty;
		setUpVectorHostMap(empty, {}, false);
		QVERIFY(OgrTemplate::remoteSpatialFilter(empty).isEmpty());
	}

	void reopensRemoteFlatGeobufOffline()
	{
		QTemporaryDir cache_directory;
		TileNetworkManager cached(networkConfig(cache_directory));
		MapperVsi::install(cached);
		MapperVsi::discardMemoryState();
		auto const server_path = QStringLiteral("/v/4/otoken/layer.fgb");
		server->setFile(server_path, fgb, "\"otoken\"");
		auto const path = remotePath(server_path);
		Map map;
		setUpVectorHostMap(map, { 556000.0, 5246000.0 });
		server->clearLog();

		// The add flow: prefetch on a worker thread, then load on this one
		// without further requests.
		auto const filter = OgrTemplate::remoteSpatialFilter(map);
		auto const crs_spec = map.getGeoreferencing().getProjectedCRSSpec();
		QString prefetch_error = QStringLiteral("not run");
		std::thread worker([&] {
			prefetch_error = OgrTemplate::prefetchRemoteFeatures(path, crs_spec, filter, {});
		});
		worker.join();
		QCOMPARE(prefetch_error, QString());
		auto const prefetch_requests = server->requests().size();
		QVERIFY(prefetch_requests > 0);

		int online_objects = 0;
		QHash<int, QColor> online_colors;
		{
			OgrTemplate remote(path, &map);
			remote.setTemplateState(Template::Configuring);
			QVERIFY2(remote.setupAndLoad(nullptr, nullptr), qPrintable(remote.errorString()));
			online_objects = std::as_const(remote).templateMap()->getNumObjects();
			QVERIFY(online_objects > 0);
			online_colors = lineSymbolColors(remote);
			QVERIFY(online_colors.contains(250));
			QCOMPARE(server->requests().size(), prefetch_requests);
		}
		// Less than half of the file was ever downloaded, so the disk cache
		// cannot hold every feature.
		QVERIFY2(server->bodyBytesServed() < fgb.size() / 2,
		         qPrintable(QString::number(server->bodyBytesServed())));

		// Reopened offline, from the TileNetworkManager disk cache alone.
		cached.setOfflineMode(true);
		MapperVsi::discardMemoryState();
		server->clearLog();
		{
			OgrTemplate remote(path, &map);
			remote.setTemplateState(Template::Configuring);
			QVERIFY2(remote.setupAndLoad(nullptr, nullptr), qPrintable(remote.errorString()));
			QCOMPARE(std::as_const(remote).templateMap()->getNumObjects(), online_objects);
			QCOMPARE(lineSymbolColors(remote), online_colors);
		}
		QVERIFY(server->requests().isEmpty());

		// Offline, a map covering the whole layer needs features which were
		// never fetched: the load fails instead of showing a partial layer.
		// (A map merely elsewhere may find its features in readahead blocks
		// of the online reads, depending on the file's Hilbert order.)
		Map whole;
		auto const grid_extent = fgb_grid * fgb_cell;
		setUpVectorHostMap(whole, { fgb_origin_x + 100.0, fgb_origin_y + 100.0 });
		auto* far_point = new PointObject(Map::getUndefinedPoint());
		far_point->setPosition(whole.getGeoreferencing().toMapCoords(
			QPointF(fgb_origin_x + grid_extent - 100.0, fgb_origin_y + grid_extent - 100.0)));
		whole.addObject(far_point);
		QVERIFY(OgrTemplate::remoteSpatialFilter(whole).contains(
			QRectF(fgb_origin_x, fgb_origin_y, grid_extent, grid_extent)));
		{
			OgrTemplate remote(path, &whole);
			remote.setTemplateState(Template::Configuring);
			QVERIFY(!remote.setupAndLoad(nullptr, nullptr));
			// Failed for the missing data, not for some unrelated reason.
			QVERIFY2(remote.errorString().contains(QLatin1String("remote"), Qt::CaseInsensitive),
			         qPrintable(remote.errorString()));
		}
		QVERIFY(server->requests().isEmpty());

		cached.setOfflineMode(false);
		MapperVsi::discardMemoryState();
		MapperVsi::install(*network);
	}
};

}  // namespace OpenOrienteering

QTEST_MAIN(OpenOrienteering::MapperVsiTest)
#include "mapper_vsi_t.moc"
