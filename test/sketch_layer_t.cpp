/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#include "sketch_layer_t.h"

#include <algorithm>
#include <cmath>
#include <variant>

#include <QBuffer>
#include <QFileInfo>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#include "collaboration/map_hub_edit_transaction.h"
#include "core/map.h"
#include "core/map_part.h"
#include "core/objects/object.h"
#include "core/sketch_layer.h"
#include "core/sketch_layer_sidecar.h"
#include "core/symbols/sketch_symbol.h"
#include "render/render_snapshot.h"
#include "render/qt_render_bridge.h"

using namespace OpenOrienteering;

namespace {

PathObject* addStroke(
        Map& map, MapPart* layer, SketchSymbol* symbol,
        MapCoordVector coords)
{
	auto* stroke = new PathObject(symbol, std::move(coords), &map);
	map.addObject(stroke, map.findPartIndex(layer));
	map.setObjectsDirty();
	return stroke;
}

/// Sorted x coordinates of the ends of erase results lying on y = 0.
std::vector<qreal> pieceEnds(const std::vector<MapCoordVector>& pieces)
{
	std::vector<qreal> ends;
	for (const auto& piece : pieces)
	{
		ends.push_back(piece.front().x());
		ends.push_back(piece.back().x());
	}
	std::sort(ends.begin(), ends.end());
	return ends;
}

qreal pathLength(const MapCoordVector& coords)
{
	qreal length = 0;
	for (std::size_t i = 1; i < coords.size(); ++i)
		length += coords[i].distanceTo(coords[i - 1]);
	return length;
}

}  // namespace

void SketchLayerTest::createsOneLayerAndLazyStyles()
{
	Map map;
	QCOMPARE(map.getNumParts(), 1);
	auto* layer = SketchLayer::ensure(map);
	QVERIFY(layer);
	QCOMPARE(map.getNumParts(), 2);
	QCOMPARE(SketchLayer::ensure(map), layer);
	QCOMPARE(SketchLayer::find(map), layer);
	QCOMPARE(SketchLayer::partIndex(map), 1);
	QCOMPARE(layer->getName(), QStringLiteral("Sketch"));

	const QColor color(219, 0, 217, 210);
	auto* medium = SketchLayer::ensureSymbol(
	    map, color, SketchLayer::Width::Medium);
	QVERIFY(medium);
	QVERIFY(medium->isHelperSymbol());
	QVERIFY(medium->isProtected());
	QCOMPARE(medium->strokeColor().rgba64(), color.rgba64());
	QCOMPARE(
	    SketchLayer::ensureSymbol(map, color, SketchLayer::Width::Medium),
	    medium);
	auto* broad = SketchLayer::ensureSymbol(
	    map, color, SketchLayer::Width::Broad);
	QVERIFY(broad != medium);
	QCOMPARE(map.getNumSymbols(), 2);
}

void SketchLayerTest::ownedLayerMetadataRoundTrips()
{
	Map original;
	const auto owner_id =
	    QStringLiteral("10000000-0000-4000-8000-000000000001");
	auto* layer = SketchLayer::create(
	    original, QStringLiteral("Field Sketches — Jul 28, 2026"),
	    owner_id, QStringLiteral("Ethan"), QDate(2026, 7, 28));

	QBuffer output;
	QVERIFY(original.exportToIODevice(output));
	QVERIFY(output.data().contains("mapper-sketch-layer-v1"));
	QVERIFY(output.data().contains(owner_id.toUtf8()));

	QBuffer input;
	input.setData(output.data());
	QVERIFY(input.open(QIODevice::ReadOnly));
	Map restored;
	QVERIFY(restored.importFromIODevice(input));
	auto* restored_layer =
	    SketchLayer::findById(restored, layer->persistentId());
	QVERIFY(restored_layer);
	QCOMPARE(restored_layer->sketchOwnerId(), owner_id);
	QCOMPARE(restored_layer->sketchOwnerName(), QStringLiteral("Ethan"));
	QCOMPARE(restored_layer->sketchCreatedOn(), QDate(2026, 7, 28));
}

void SketchLayerTest::readOnlySidecarRoundTripsVectorLayers()
{
	QTemporaryDir root;
	QVERIFY(root.isValid());
	qputenv("MAPPER_FIELD_SKETCH_ROOT", root.path().toUtf8());
	const auto reset_root =
	    qScopeGuard([] { qunsetenv("MAPPER_FIELD_SKETCH_ROOT"); });

	Map source;
	const auto owner_id =
	    QStringLiteral("10000000-0000-4000-8000-000000000002");
	auto* layer = SketchLayer::create(
	    source, QStringLiteral("Field Sketches — Jul 28, 2026"),
	    owner_id, QStringLiteral("Ethan"), QDate(2026, 7, 28));
	auto* symbol = SketchLayer::ensureSymbol(
	    source, QColor(20, 80, 220, 190), SketchLayer::Width::Broad);
	addStroke(
	    source, layer, symbol,
	    {MapCoord(-5000, 1000), MapCoord(0, -1200),
	     MapCoord(8000, 2200)});

	QString error;
	const auto key = QStringLiteral(
	    "map-hub:https://maps.example.test:"
	    "20000000-0000-4000-8000-000000000001");
	QVERIFY2(SketchLayerSidecar::save(source, key, &error),
	         qPrintable(error));
	QVERIFY(QFileInfo::exists(SketchLayerSidecar::pathForKey(key)));

	Map restored;
	QVERIFY2(SketchLayerSidecar::load(restored, key, &error),
	         qPrintable(error));
	auto* restored_layer =
	    SketchLayer::findById(restored, layer->persistentId());
	QVERIFY(restored_layer);
	QCOMPARE(restored_layer->getName(), layer->getName());
	QCOMPARE(restored_layer->sketchOwnerId(), owner_id);
	QCOMPARE(restored_layer->getNumObjects(), 1);
	const auto* restored_path =
	    dynamic_cast<const PathObject*>(restored_layer->getObject(0));
	QVERIFY(restored_path);
	QCOMPARE(restored_path->getCoordinateCount(),
	         MapCoordVector::size_type(3));
	QCOMPARE(restored_path->getCoordinate(1), MapCoord(0, -1200));
	const auto* restored_symbol =
	    dynamic_cast<const SketchSymbol*>(restored_path->getSymbol());
	QVERIFY(restored_symbol);
	QCOMPARE(restored_symbol->strokeColor().rgba64(),
	         symbol->strokeColor().rgba64());
	QCOMPARE(restored_symbol->getLineWidth(), symbol->getLineWidth());
}

void SketchLayerTest::roundTripsAsNativeVectorData()
{
	Map original;
	auto* layer = SketchLayer::ensure(original);
	const QColor color(12, 126, 240, 192);
	auto* symbol = SketchLayer::ensureSymbol(
	    original, color, SketchLayer::Width::Fine);
	auto* stroke = addStroke(
	    original, layer, symbol,
	    {MapCoord(-2500, 1000), MapCoord(0, -750), MapCoord(3200, 1500)});
	const auto stroke_id = stroke->persistentId();
	const auto symbol_id = symbol->persistentId();
	const auto layer_id = layer->persistentId();

	QBuffer output;
	QVERIFY(original.exportToIODevice(output));
	const auto bytes = output.data();
	QVERIFY(bytes.contains("kind=\"mapper-sketch-v1\""));
	QVERIFY(bytes.contains("<sketch_symbol"));
	QVERIFY(bytes.contains(color.name(QColor::HexArgb).toUtf8()));
	QVERIFY(!bytes.contains("data:image/png"));

	QBuffer input;
	input.setData(bytes);
	QVERIFY(input.open(QIODevice::ReadOnly));
	Map restored;
	QVERIFY(restored.importFromIODevice(input));
	auto* restored_layer = SketchLayer::find(restored);
	QVERIFY(restored_layer);
	QCOMPARE(restored_layer->persistentId(), layer_id);
	QCOMPARE(restored_layer->getNumObjects(), 1);
	QCOMPARE(restored_layer->getObject(0)->persistentId(), stroke_id);
	const auto* restored_symbol = dynamic_cast<const SketchSymbol*>(
	    restored_layer->getObject(0)->getSymbol());
	QVERIFY(restored_symbol);
	QCOMPARE(restored_symbol->persistentId(), symbol_id);
	QCOMPARE(restored_symbol->strokeColor().rgba64(), color.rgba64());
	QVERIFY(!restored_symbol->isFilled());
	QCOMPARE(
	    restored_symbol->getLineWidth(),
	    qRound(1000 * SketchLayer::widthMillimeters(
	                      SketchLayer::Width::Fine)));
}

void SketchLayerTest::encodesAsConnectedEditingEntities()
{
	Map map;
	auto* layer = SketchLayer::ensure(map);
	const QColor color(8, 92, 230, 176);
	auto* symbol = SketchLayer::ensureSymbol(
	    map, color, SketchLayer::Width::Medium);
	auto* stroke = addStroke(
	    map, layer, symbol,
	    {MapCoord(-1000, 0), MapCoord(1000, 0)});

	MapHubEditTransaction transaction;
	transaction.client_instance_id =
	    QStringLiteral("40000000-0000-4000-8000-000000000101");
	transaction.client_sequence = 1;
	transaction.transaction_id =
	    QStringLiteral("40000000-0000-4000-8000-000000000102");
	transaction.expected_stream_hash = QString(64, QLatin1Char('0'));
	transaction.expected_workspace_revision_id =
	    QStringLiteral("50000000-0000-4000-8000-000000000101");
	transaction.expected_project_revision_id =
	    QStringLiteral("50000000-0000-4000-8000-000000000102");
	transaction.operations = {
	    {MapHubEditOperation::Kind::PutPart,
	     layer->persistentId(), {}, {}, 0, layer->getName()},
	    {MapHubEditOperation::Kind::PutSymbol,
	     symbol->persistentId(), {}, {}, 0,
	     MapHubEditTransaction::symbolFragment(*symbol, map)},
	    {MapHubEditOperation::Kind::PutObject,
	     stroke->persistentId(), layer->persistentId(), {}, 0,
	     MapHubEditTransaction::objectFragment(*stroke)},
	};

	QString error;
	QVERIFY2(transaction.isValid(&error), qPrintable(error));
	const auto bytes = transaction.canonicalBytes(&error);
	QVERIFY2(!bytes.isEmpty(), qPrintable(error));
	QVERIFY(bytes.contains("\"part.put\""));
	QVERIFY(bytes.contains("\"symbol.put\""));
	QVERIFY(bytes.contains("\"object.put\""));
	QVERIFY(bytes.contains("mapper-sketch-v1"));
	QVERIFY(bytes.contains(color.name(QColor::HexArgb).toUtf8()));
	QCOMPARE(map.getNumColors(), 0);
}

void SketchLayerTest::simplifiesDenseInputWithoutRasterStorage()
{
	std::vector<MapCoordF> sampled;
	sampled.reserve(4000);
	for (int i = 0; i < 4000; ++i)
	{
		const auto x = qreal(i) * 4;
		sampled.emplace_back(x, 500 * std::sin(x / 450));
	}
	const auto simplified = SketchLayer::simplify(sampled, 8);
	QVERIFY(simplified.size() < sampled.size() / 10);
	QCOMPARE(simplified.front(), sampled.front());
	QCOMPARE(simplified.back(), sampled.back());

	Map map;
	auto* layer = SketchLayer::ensure(map);
	auto* symbol = SketchLayer::ensureSymbol(
	    map, QColor(Qt::red), SketchLayer::Width::Medium);
	MapCoordVector coords;
	coords.reserve(simplified.size());
	for (const auto& point : simplified)
		coords.emplace_back(point);
	addStroke(map, layer, symbol, std::move(coords));

	QBuffer output;
	QVERIFY(map.exportToIODevice(output));
	QVERIFY(output.data().size() < 32 * 1024);
	QVERIFY(!output.data().contains(".png"));
	QVERIFY(!output.data().contains("Draft @"));
}

void SketchLayerTest::erasesContinuousCrossingsBetweenSparseEvents()
{
	Map map;
	auto* layer = SketchLayer::ensure(map);
	auto* symbol = SketchLayer::ensureSymbol(
	    map, QColor(Qt::black), SketchLayer::Width::Medium);
	auto* stroke = addStroke(
	    map, layer, symbol,
	    {MapCoord(-5000, 0), MapCoord(5000, 0)});

	QVERIFY(SketchLayer::intersectsStroke(
	    {MapCoordF(0, -10), MapCoordF(0, 10)}, *stroke, 0.001));
	QVERIFY(SketchLayer::intersectsStroke(
	    {MapCoordF(-10, 1), MapCoordF(10, 1)}, *stroke, 1));
	QVERIFY(!SketchLayer::intersectsStroke(
	    {MapCoordF(-10, 1.001), MapCoordF(10, 1.001)},
	    *stroke, 1));
}

void SketchLayerTest::lassoFillRoundTripsAndStaysDistinct()
{
	Map map;
	auto* layer = SketchLayer::ensure(map);
	const QColor color(30, 160, 60, 220);
	const auto fill = SketchLayer::lassoFill(color);
	QCOMPARE(fill.rgb(), color.rgb());
	QVERIFY(fill.alpha() > 0 && fill.alpha() < 128);

	auto* outline = SketchLayer::ensureSymbol(
	    map, color, SketchLayer::Width::Medium);
	auto* area = SketchLayer::ensureSymbol(
	    map, color, SketchLayer::Width::Medium, fill);
	QVERIFY(outline != area);
	QVERIFY(!outline->isFilled());
	QVERIFY(area->isFilled());
	QVERIFY(area->getName() != outline->getName());
	QVERIFY(!area->equals(outline));
	QCOMPARE(SketchLayer::findSymbol(map, color, SketchLayer::Width::Medium),
	         outline);
	QCOMPARE(SketchLayer::findSymbol(
	             map, color, SketchLayer::Width::Medium, fill),
	         area);
	QCOMPARE(map.getNumSymbols(), 2);

	auto* lasso = addStroke(
	    map, layer, area,
	    {MapCoord(0.0, 0.0), MapCoord(10.0, 0.0), MapCoord(5.0, 8.0)});
	lasso->closeAllParts();
	const auto lasso_id = lasso->persistentId();

	const auto fragment = MapHubEditTransaction::symbolFragment(*area, map);
	QVERIFY(fragment.contains(
	    QStringLiteral("fill=\"%1\"").arg(fill.name(QColor::HexArgb))));
	QVERIFY(!MapHubEditTransaction::symbolFragment(*outline, map)
	             .contains(QStringLiteral("fill=")));

	QBuffer output;
	QVERIFY(map.exportToIODevice(output));
	QBuffer input;
	input.setData(output.data());
	QVERIFY(input.open(QIODevice::ReadOnly));
	Map restored;
	QVERIFY(restored.importFromIODevice(input));
	auto* restored_layer = SketchLayer::find(restored);
	QVERIFY(restored_layer);
	QCOMPARE(restored_layer->getNumObjects(), 1);
	const auto* restored_lasso = restored_layer->getObject(0)->asPath();
	QCOMPARE(restored_lasso->persistentId(), lasso_id);
	QVERIFY(restored_lasso->parts().front().isClosed());
	const auto* restored_area =
	    dynamic_cast<const SketchSymbol*>(restored_lasso->getSymbol());
	QVERIFY(restored_area);
	QVERIFY(restored_area->isFilled());
	QCOMPARE(restored_area->fillColor().rgba64(), fill.rgba64());

	// The read-only field sidecar keeps the fill too.
	QTemporaryDir root;
	QVERIFY(root.isValid());
	qputenv("MAPPER_FIELD_SKETCH_ROOT", root.path().toUtf8());
	const auto reset_root =
	    qScopeGuard([] { qunsetenv("MAPPER_FIELD_SKETCH_ROOT"); });
	Map source;
	auto* owned = SketchLayer::create(
	    source, QStringLiteral("Field Sketches"),
	    QStringLiteral("10000000-0000-4000-8000-000000000003"),
	    QStringLiteral("Ethan"), QDate(2026, 12, 7));
	auto* owned_area = SketchLayer::ensureSymbol(
	    source, color, SketchLayer::Width::Fine, fill);
	addStroke(source, owned, owned_area,
	          {MapCoord(0.0, 0.0), MapCoord(10.0, 0.0), MapCoord(5.0, 8.0)})
	    ->closeAllParts();
	QString error;
	const auto key = QStringLiteral("local:lasso-fill-test");
	QVERIFY2(SketchLayerSidecar::save(source, key, &error), qPrintable(error));
	Map loaded;
	QVERIFY2(SketchLayerSidecar::load(loaded, key, &error), qPrintable(error));
	auto* loaded_layer = SketchLayer::findById(loaded, owned->persistentId());
	QVERIFY(loaded_layer);
	QCOMPARE(loaded_layer->getNumObjects(), 1);
	const auto* loaded_path = loaded_layer->getObject(0)->asPath();
	QVERIFY(loaded_path->parts().front().isClosed());
	const auto* loaded_area =
	    dynamic_cast<const SketchSymbol*>(loaded_path->getSymbol());
	QVERIFY(loaded_area && loaded_area->isFilled());
	QCOMPARE(loaded_area->fillColor().rgba64(), fill.rgba64());
}

void SketchLayerTest::eraserCutsStrokes()
{
	Map map;
	auto* layer = SketchLayer::ensure(map);
	auto* symbol = SketchLayer::ensureSymbol(
	    map, QColor(Qt::black), SketchLayer::Width::Medium);
	const auto half_width =
	    0.5 * SketchLayer::widthMillimeters(SketchLayer::Width::Medium);
	auto* stroke = addStroke(
	    map, layer, symbol, {MapCoord(-50.0, 0.0), MapCoord(50.0, 0.0)});
	const qreal radius = 2;
	const auto gap_end = radius + half_width;

	// A pass across the middle leaves two pieces, the caps at the edge of
	// the eraser.
	auto across = SketchLayer::erase(
	    *stroke, {MapCoordF(0, -10), MapCoordF(0, 10)}, radius);
	QVERIFY(across.has_value());
	QCOMPARE(across->size(), std::size_t(2));
	auto ends = pieceEnds(*across);
	QCOMPARE(ends.front(), qreal(-50));
	QCOMPARE(ends.back(), qreal(50));
	QVERIFY(std::abs(ends[1] + gap_end) < 0.02);
	QVERIFY(std::abs(ends[2] - gap_end) < 0.02);

	// A tap cuts the same gap.
	auto tap = SketchLayer::erase(*stroke, {MapCoordF(0, 0)}, radius);
	QVERIFY(tap.has_value());
	QCOMPARE(tap->size(), std::size_t(2));
	ends = pieceEnds(*tap);
	QVERIFY(std::abs(ends[1] + gap_end) < 0.02);
	QVERIFY(std::abs(ends[2] - gap_end) < 0.02);

	// Trimming an end leaves one piece and no dot beyond the eraser.
	auto trim = SketchLayer::erase(
	    *stroke, {MapCoordF(49, -10), MapCoordF(49, 10)}, radius);
	QVERIFY(trim.has_value());
	QCOMPARE(trim->size(), std::size_t(1));
	ends = pieceEnds(*trim);
	QCOMPARE(ends.front(), qreal(-50));
	QVERIFY(std::abs(ends.back() - (49 - gap_end)) < 0.02);

	// Scrubbing along the whole stroke removes it.
	auto scrub = SketchLayer::erase(
	    *stroke, {MapCoordF(-60, 0.5), MapCoordF(60, -0.5)}, radius);
	QVERIFY(scrub.has_value());
	QVERIFY(scrub->empty());

	// A pass that misses changes nothing.
	QVERIFY(!SketchLayer::erase(
	             *stroke, {MapCoordF(-10, 5), MapCoordF(10, 5)}, radius)
	             .has_value());
}

void SketchLayerTest::eraserCutsClosedLoopsAndAreas()
{
	Map map;
	auto* layer = SketchLayer::ensure(map);
	const QColor color(Qt::blue);
	auto* outline = SketchLayer::ensureSymbol(
	    map, color, SketchLayer::Width::Fine);
	const auto half_width =
	    0.5 * SketchLayer::widthMillimeters(SketchLayer::Width::Fine);
	const MapCoordVector square{
	    MapCoord(-10.0, -10.0), MapCoord(10.0, -10.0),
	    MapCoord(10.0, 10.0), MapCoord(-10.0, 10.0)};
	auto* loop = addStroke(map, layer, outline, square);
	loop->closeAllParts();

	// A cut away from the start point leaves one open piece, not two.
	auto opened = SketchLayer::erase(
	    *loop, {MapCoordF(5, 0), MapCoordF(15, 0)}, 1);
	QVERIFY(opened.has_value());
	QCOMPARE(opened->size(), std::size_t(1));
	QVERIFY(std::abs(pathLength(opened->front())
	                 - (80 - 2 * (1 + half_width))) < 0.05);

	// An area loses what the eraser covers: a tap inside makes a hole ...
	auto* area_symbol = SketchLayer::ensureSymbol(
	    map, color, SketchLayer::Width::Fine, SketchLayer::lassoFill(color));
	auto* area = addStroke(map, layer, area_symbol, square);
	area->closeAllParts();
	auto holed = SketchLayer::erase(*area, {MapCoordF(0, 0)}, 3);
	QVERIFY(holed.has_value());
	QCOMPARE(holed->size(), std::size_t(1));
	PathObject holed_area(area_symbol, holed->front(), &map);
	QCOMPARE(holed_area.parts().size(), std::size_t(2));
	for (const auto& part : holed_area.parts())
		QVERIFY(part.isClosed());

	// ... and a band across splits it into two areas of one object.
	auto split = SketchLayer::erase(
	    *area, {MapCoordF(-15, 0), MapCoordF(15, 0)}, 2);
	QVERIFY(split.has_value());
	QCOMPARE(split->size(), std::size_t(1));
	PathObject split_area(area_symbol, split->front(), &map);
	QCOMPARE(split_area.parts().size(), std::size_t(2));

	// Passing near but outside the area leaves it alone.
	QVERIFY(!SketchLayer::erase(
	             *area, {MapCoordF(-15, 13), MapCoordF(15, 13)}, 2)
	             .has_value());

	// Covering it entirely removes it.
	auto gone = SketchLayer::erase(
	    *area, {MapCoordF(-20, 0), MapCoordF(20, 0)}, 15);
	QVERIFY(gone.has_value());
	QVERIFY(gone->empty());
}

void SketchLayerTest::rendersLassoFillUnderOutline()
{
	Map map;
	auto* layer = SketchLayer::ensure(map);
	const QColor color(240, 38, 50, 220);
	auto* symbol = SketchLayer::ensureSymbol(
	    map, color, SketchLayer::Width::Medium, SketchLayer::lassoFill(color));
	addStroke(
	    map, layer, symbol,
	    {MapCoord(-10.0, 0.0), MapCoord(0.0, 5.0), MapCoord(10.0, 0.0)})
	    ->closeAllParts();

	const auto snapshot = map.publishRenderSnapshot();
	const auto bounds = render::fromQRectF(
	    map.calculateExtent(true).adjusted(-2, -2, 2, 2));
	const auto visible = snapshot->buildIR(
	    {bounds, 20, RenderConfig::Tool, 1});
	QCOMPARE(visible->commands.size(), std::size_t(2));
	const auto* fill =
	    std::get_if<render::FillPath>(&visible->commands.front());
	QVERIFY(fill);
	QCOMPARE(render::toQColor(fill->color).rgba64(),
	         SketchLayer::lassoFill(color).rgba64());
	QVERIFY(std::get_if<render::StrokePath>(&visible->commands.back()));
}

void SketchLayerTest::rendersOnlyWithHelperLayersEnabled()
{
	Map map;
	auto* layer = SketchLayer::ensure(map);
	const QColor color(240, 38, 50, 180);
	auto* symbol = SketchLayer::ensureSymbol(
	    map, color, SketchLayer::Width::Broad);
	addStroke(
	    map, layer, symbol,
	    {MapCoord(-1000, 0), MapCoord(0, 500), MapCoord(1000, 0)});

	const auto snapshot = map.publishRenderSnapshot();
	const auto bounds = render::fromQRectF(
	    map.calculateExtent(true).adjusted(-2, -2, 2, 2));
	const auto hidden = snapshot->buildIR(
	    {bounds, 20, RenderConfig::NoOptions, 1});
	QVERIFY(hidden->commands.empty());
	const auto visible = snapshot->buildIR(
	    {bounds, 20, RenderConfig::Tool, 1});
	QCOMPARE(visible->commands.size(), std::size_t(1));
	const auto* stroke =
	    std::get_if<render::StrokePath>(&visible->commands.front());
	QVERIFY(stroke);
	QCOMPARE(render::toQColor(stroke->color).rgba64(), color.rgba64());
	QVERIFY(stroke->style.width >=
	        SketchLayer::widthMillimeters(SketchLayer::Width::Broad));
}

namespace {
[[maybe_unused]] const auto qpa_selected =
    qputenv("QT_QPA_PLATFORM", "offscreen");
}

QTEST_MAIN(SketchLayerTest)
