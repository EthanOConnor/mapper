/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#include "core/sketch_layer.h"

#include <algorithm>
#include <cmath>

#include <QString>
#include <QCoreApplication>
#include <QLineF>
#include <QLocale>

#include <clipper2/clipper.core.h>
#include <clipper2/clipper.engine.h>
#include <clipper2/clipper.offset.h>

#include "core/map.h"
#include "core/map_part.h"
#include "core/objects/object.h"
#include "core/symbols/sketch_symbol.h"
#include "core/symbols/symbol.h"

namespace OpenOrienteering {

namespace {

constexpr auto layer_name = "Sketch";

Clipper2Lib::Point64 toNative(const MapCoordF& coord)
{
	const MapCoord native(coord);
	return {native.nativeX(), native.nativeY()};
}

MapCoord fromNative(const Clipper2Lib::Point64& point,
                    MapCoord::Flags flags = {})
{
	return MapCoord::fromNative(qint32(point.x), qint32(point.y), flags);
}

qreal nativeLength(const Clipper2Lib::Path64& path)
{
	qreal length = 0;
	for (std::size_t i = 1; i < path.size(); ++i)
		length += std::hypot(qreal(path[i].x - path[i - 1].x),
		                     qreal(path[i].y - path[i - 1].y));
	return length;
}

/// The area within delta (native units) of a continuous eraser path.
Clipper2Lib::Paths64 eraserRegion(
        const std::vector<MapCoordF>& eraser, double delta)
{
	Clipper2Lib::Path64 path;
	path.reserve(eraser.size());
	for (const auto& coord : eraser)
	{
		const auto point = toNative(coord);
		if (path.empty() || path.back() != point)
			path.push_back(point);
	}
	Clipper2Lib::Paths64 region;
	if (path.size() == 1)
	{
		// A tap: a disc, independent of how Clipper offsets a single point.
		constexpr int steps = 48;
		Clipper2Lib::Path64 disc;
		disc.reserve(steps);
		for (int i = 0; i < steps; ++i)
		{
			const auto angle = 2 * 3.14159265358979323846 * i / steps;
			disc.emplace_back(
			    path.front().x + std::llround(delta * std::cos(angle)),
			    path.front().y + std::llround(delta * std::sin(angle)));
		}
		region.push_back(std::move(disc));
		return region;
	}
	Clipper2Lib::ClipperOffset offset;
	offset.ArcTolerance(std::max(2.0, 0.005 * delta));
	offset.AddPath(path, Clipper2Lib::JoinType::Round,
	               Clipper2Lib::EndType::Round);
	offset.Execute(delta, region);
	return region;
}

bool boundsOverlap(const Clipper2Lib::Paths64& a,
                   const Clipper2Lib::Paths64& b)
{
	const auto ra = Clipper2Lib::GetBounds(a);
	const auto rb = Clipper2Lib::GetBounds(b);
	return ra.left <= rb.right && rb.left <= ra.right
	    && ra.top <= rb.bottom && rb.top <= ra.bottom;
}

/// Joins the two pieces of a closed loop that meet at its start point,
/// in whichever direction the clipper returned them.
void rejoinAtSeam(Clipper2Lib::Paths64& pieces,
                  const Clipper2Lib::Point64& seam)
{
	std::vector<std::size_t> touching;
	for (std::size_t i = 0; i < pieces.size(); ++i)
	{
		if (pieces[i].front() == seam || pieces[i].back() == seam)
			touching.push_back(i);
	}
	if (touching.size() != 2)
		return;
	auto& first = pieces[touching[0]];
	auto& second = pieces[touching[1]];
	if (first.back() != seam)
		std::reverse(first.begin(), first.end());
	if (second.front() != seam)
		std::reverse(second.begin(), second.end());
	first.insert(first.end(), second.begin() + 1, second.end());
	pieces.erase(pieces.begin() + std::ptrdiff_t(touching[1]));
}

qreal distanceSquaredToSegment(
        const MapCoordF& point, const MapCoordF& start, const MapCoordF& end)
{
	const auto segment = end - start;
	const auto length_squared = segment.lengthSquared();
	if (length_squared <= 0)
		return point.distanceSquaredTo(start);
	const auto projection = std::clamp(
	    MapCoordF::dotProduct(point - start, segment) / length_squared,
	    qreal(0), qreal(1));
	const auto nearest = start + projection * segment;
	return point.distanceSquaredTo(nearest);
}

qreal distanceSquaredBetweenSegments(
        const MapCoordF& a0, const MapCoordF& a1,
        const MapCoordF& b0, const MapCoordF& b1)
{
	QPointF intersection;
	if (QLineF(a0, a1).intersects(QLineF(b0, b1), &intersection)
	    == QLineF::BoundedIntersection)
		return 0;
	return std::min({
	    distanceSquaredToSegment(a0, b0, b1),
	    distanceSquaredToSegment(a1, b0, b1),
	    distanceSquaredToSegment(b0, a0, a1),
	    distanceSquaredToSegment(b1, a0, a1),
	});
}

void retainDouglasPeucker(
        const std::vector<MapCoordF>& points, std::size_t first,
        std::size_t last, qreal tolerance_squared,
        std::vector<bool>& retained)
{
	if (last <= first + 1)
		return;
	auto best_index = first;
	auto best_distance = qreal(0);
	for (auto i = first + 1; i < last; ++i)
	{
		const auto distance =
		    distanceSquaredToSegment(points[i], points[first], points[last]);
		if (distance > best_distance)
		{
			best_distance = distance;
			best_index = i;
		}
	}
	if (best_distance <= tolerance_squared)
		return;
	retained[best_index] = true;
	retainDouglasPeucker(
	    points, first, best_index, tolerance_squared, retained);
	retainDouglasPeucker(
	    points, best_index, last, tolerance_squared, retained);
}

}  // namespace

QString SketchLayer::layerName()
{
	return QString::fromLatin1(layer_name);
}

QString SketchLayer::defaultLayerName(const QDate& date)
{
	return QCoreApplication::translate(
	           "SketchLayer", "Field Sketches — %1")
	    .arg(QLocale().toString(date, QLocale::ShortFormat));
}

qreal SketchLayer::widthMillimeters(Width width) noexcept
{
	switch (width)
	{
	case Width::Fine: return 0.18;
	case Width::Broad: return 0.70;
	case Width::Medium: return 0.35;
	}
	return 0.35;
}

QString SketchLayer::widthName(Width width)
{
	switch (width)
	{
	case Width::Fine: return QStringLiteral("Fine");
	case Width::Broad: return QStringLiteral("Broad");
	case Width::Medium: return QStringLiteral("Medium");
	}
	return QStringLiteral("Medium");
}

SketchLayer::Width SketchLayer::widthFromSetting(int value) noexcept
{
	switch (value)
	{
	case 0: return Width::Fine;
	case 2: return Width::Broad;
	default: return Width::Medium;
	}
}

int SketchLayer::widthSetting(Width width) noexcept
{
	return static_cast<int>(width);
}

bool SketchLayer::isSketchSymbol(const Symbol* symbol) noexcept
{
	return dynamic_cast<const SketchSymbol*>(symbol);
}

bool SketchLayer::isSketchObject(const Object* object) noexcept
{
	return object && isSketchSymbol(object->getSymbol());
}

bool SketchLayer::isSketchPart(const MapPart* part) noexcept
{
	if (!part)
		return false;
	if (part->hasSketchLayerMetadata())
		return true;
	if (part->getName() == QLatin1String(layer_name))
		return true;
	return part->existsObject(
	    [](const Object* object) { return isSketchObject(object); });
}

MapPart* SketchLayer::find(Map& map) noexcept
{
	return const_cast<MapPart*>(find(static_cast<const Map&>(map)));
}

const MapPart* SketchLayer::find(const Map& map) noexcept
{
	for (int i = 0; i < map.getNumParts(); ++i)
	{
		const auto* part = map.getPart(i);
		if (part->existsObject(
		        [](const Object* object) { return isSketchObject(object); }))
			return part;
	}
	for (int i = 0; i < map.getNumParts(); ++i)
	{
		const auto* part = map.getPart(i);
		if (part->getName() == QLatin1String(layer_name))
			return part;
	}
	return nullptr;
}

std::vector<MapPart*> SketchLayer::all(Map& map)
{
	std::vector<MapPart*> result;
	for (int i = 0; i < map.getNumParts(); ++i)
		if (isSketchPart(map.getPart(i)))
			result.push_back(map.getPart(i));
	return result;
}

std::vector<const MapPart*> SketchLayer::all(const Map& map)
{
	std::vector<const MapPart*> result;
	for (int i = 0; i < map.getNumParts(); ++i)
		if (isSketchPart(map.getPart(i)))
			result.push_back(map.getPart(i));
	return result;
}

MapPart* SketchLayer::findById(Map& map, const QString& id) noexcept
{
	for (auto* part : all(map))
		if (part->persistentId() == id)
			return part;
	return nullptr;
}

MapPart* SketchLayer::create(
        Map& map, const QString& name, const QString& owner_id,
        const QString& owner_name, const QDate& created_on)
{
	auto* part = new MapPart(name, &map);
	part->setSketchLayerMetadata(owner_id, owner_name, created_on);
	map.addPart(part, map.getNumParts());
	return part;
}

MapPart* SketchLayer::ensure(Map& map)
{
	if (auto* existing = find(map))
		return existing;
	auto* part = new MapPart(layerName(), &map);
	map.addPart(part, map.getNumParts());
	return part;
}

int SketchLayer::partIndex(const Map& map) noexcept
{
	const auto* part = find(map);
	return part ? map.findPartIndex(part) : -1;
}

SketchSymbol* SketchLayer::findSymbol(
        Map& map, const QColor& color, Width width,
        const QColor& fill) noexcept
{
	const auto width_native =
	    qRound(1000 * widthMillimeters(width));
	const auto filled = fill.isValid() && fill.alpha() > 0;
	for (int i = 0; i < map.getNumSymbols(); ++i)
	{
		auto* symbol = dynamic_cast<SketchSymbol*>(map.getSymbol(i));
		if (symbol && symbol->strokeColor().rgba64() == color.rgba64()
		    && symbol->getLineWidth() == width_native
		    && symbol->isFilled() == filled
		    && (!filled
		        || symbol->fillColor().rgba64() == fill.rgba64()))
			return symbol;
	}
	return nullptr;
}

SketchSymbol* SketchLayer::ensureSymbol(
        Map& map, const QColor& color, Width width, const QColor& fill)
{
	if (auto* existing = findSymbol(map, color, width, fill))
		return existing;
	auto* symbol = new SketchSymbol;
	symbol->setStrokeColor(color.isValid() ? color : QColor(Qt::black));
	symbol->setFillColor(fill);
	symbol->setLineWidth(widthMillimeters(width));
	symbol->setName(
	    (symbol->isFilled() ? QStringLiteral("Sketch area %1 — %2")
	                        : QStringLiteral("Sketch %1 — %2"))
	        .arg(symbol->strokeColor().name(QColor::HexRgb).toUpper(),
	             widthName(width)));
	symbol->setDescription(QStringLiteral("mapper-sketch-v1"));
	map.addSymbol(symbol, map.getNumSymbols());
	return symbol;
}

QColor SketchLayer::lassoFill(const QColor& color)
{
	auto fill = color.isValid() ? color : QColor(Qt::black);
	fill.setAlpha(77);  // 30 %: templates and other strokes stay legible
	return fill;
}

std::vector<MapCoordF> SketchLayer::simplify(
        const std::vector<MapCoordF>& points, qreal tolerance)
{
	if (points.size() <= 2 || tolerance <= 0)
		return points;
	std::vector<bool> retained(points.size(), false);
	retained.front() = true;
	retained.back() = true;
	retainDouglasPeucker(
	    points, 0, points.size() - 1, tolerance * tolerance, retained);
	std::vector<MapCoordF> result;
	result.reserve(points.size());
	for (std::size_t i = 0; i < points.size(); ++i)
	{
		if (retained[i])
			result.push_back(points[i]);
	}
	return result;
}

bool SketchLayer::intersectsStroke(
        const std::vector<MapCoordF>& eraser,
        const PathObject& stroke, qreal tolerance)
{
	if (eraser.empty() || tolerance < 0)
		return false;
	stroke.update();
	const auto tolerance_squared = tolerance * tolerance;
	for (const auto& part : stroke.parts())
	{
		const auto& path_coords = part.path_coords;
		if (path_coords.empty())
			continue;
		if (path_coords.size() == 1)
		{
			for (std::size_t e = 1; e < eraser.size(); ++e)
			{
				if (distanceSquaredToSegment(
				        path_coords.front().pos, eraser[e - 1], eraser[e])
				    <= tolerance_squared)
					return true;
			}
			continue;
		}
		for (std::size_t p = 1; p < path_coords.size(); ++p)
		{
			if (eraser.size() == 1
			    && distanceSquaredToSegment(
			           eraser.front(), path_coords[p - 1].pos,
			           path_coords[p].pos)
			           <= tolerance_squared)
				return true;
			for (std::size_t e = 1; e < eraser.size(); ++e)
			{
				if (distanceSquaredBetweenSegments(
				        eraser[e - 1], eraser[e],
				        path_coords[p - 1].pos, path_coords[p].pos)
				    <= tolerance_squared)
					return true;
			}
		}
	}
	return false;
}

std::optional<std::vector<MapCoordVector>> SketchLayer::erase(
        const PathObject& object,
        const std::vector<MapCoordF>& eraser, qreal radius)
{
	using namespace Clipper2Lib;
	const auto* symbol = dynamic_cast<const SketchSymbol*>(object.getSymbol());
	if (!symbol || eraser.empty() || radius <= 0)
		return std::nullopt;
	object.update();
	const auto& parts = object.parts();
	if (parts.empty())
		return std::nullopt;
	const auto width_native = qreal(symbol->getLineWidth());
	const auto filled = symbol->isFilled()
	    && std::all_of(parts.begin(), parts.end(),
	                   [](const PathPart& part) { return part.isClosed(); });

	if (filled)
	{
		// Areas lose what the eraser covers; their outline follows the cut.
		Paths64 subject;
		for (const auto& part : parts)
		{
			Path64 polygon;
			for (const auto& coord : part.path_coords)
				polygon.push_back(toNative(coord.pos));
			if (polygon.size() > 1 && polygon.front() == polygon.back())
				polygon.pop_back();
			if (polygon.size() >= 3)
				subject.push_back(std::move(polygon));
		}
		const auto region = eraserRegion(eraser, 1000 * radius);
		if (subject.empty() || region.empty() || !boundsOverlap(subject, region))
			return std::nullopt;
		Clipper64 clipper;
		clipper.AddSubject(subject);
		clipper.AddClip(region);
		Paths64 remaining;
		clipper.Execute(ClipType::Difference, FillRule::NonZero, remaining);
		Clipper64 merge;
		merge.AddSubject(subject);
		Paths64 merged;
		merge.Execute(ClipType::Union, FillRule::NonZero, merged);
		const auto before = std::abs(Area(merged));
		const auto after = std::abs(Area(remaining));
		if (before - after <= 1e-6 * std::max(before, 1.0))
			return std::nullopt;
		std::vector<MapCoordVector> result;
		MapCoordVector coords;
		const auto minimum_area = 0.25 * width_native * width_native;
		for (const auto& polygon : remaining)
		{
			if (polygon.size() < 3 || std::abs(Area(polygon)) < minimum_area)
				continue;
			for (const auto& point : polygon)
				coords.push_back(fromNative(point));
			coords.push_back(fromNative(
			    polygon.front(),
			    MapCoord::Flags(MapCoord::ClosePoint) | MapCoord::HolePoint));
		}
		if (!coords.empty())
			result.push_back(std::move(coords));
		return result;
	}

	// The centerline is cut back by half the stroke width more than the
	// eraser radius, so that the round caps end at the eraser's edge.
	const auto tolerance = radius + 0.0005 * width_native;
	if (!intersectsStroke(eraser, object, tolerance))
		return std::nullopt;
	const auto region = eraserRegion(eraser, 1000 * tolerance);
	std::vector<MapCoordVector> result;
	for (const auto& part : parts)
	{
		Path64 line;
		for (const auto& coord : part.path_coords)
		{
			const auto point = toNative(coord.pos);
			if (line.empty() || line.back() != point)
				line.push_back(point);
		}
		if (line.size() == 1)
			line.push_back(line.front());
		Clipper64 clipper;
		clipper.AddOpenSubject({line});
		clipper.AddClip(region);
		Paths64 closed, pieces;
		clipper.Execute(ClipType::Difference, FillRule::NonZero, closed, pieces);
		if (part.isClosed())
			rejoinAtSeam(pieces, line.front());
		for (const auto& piece : pieces)
		{
			// Leftovers shorter than the stroke is wide would only be dots.
			if (piece.size() < 2 || nativeLength(piece) < width_native)
				continue;
			MapCoordVector coords;
			coords.reserve(piece.size());
			for (const auto& point : piece)
				coords.push_back(fromNative(point));
			result.push_back(std::move(coords));
		}
	}
	return result;
}

}  // namespace OpenOrienteering
