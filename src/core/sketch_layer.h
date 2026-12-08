/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#ifndef OPENORIENTEERING_SKETCH_LAYER_H
#define OPENORIENTEERING_SKETCH_LAYER_H

#include <optional>
#include <vector>

#include <QColor>
#include <QDate>
#include <QString>

#include "core/map_coord.h"

namespace OpenOrienteering {

class Map;
class MapPart;
class Object;
class PathObject;
class SketchSymbol;
class Symbol;

/**
 * Map-native model helpers for Mapper's single seamless sketch layer.
 */
class SketchLayer
{
public:
	enum class Width
	{
		Fine,
		Medium,
		Broad
	};

	static QString layerName();
	static QString defaultLayerName(const QDate& date);
	static qreal widthMillimeters(Width width) noexcept;
	static QString widthName(Width width);
	static Width widthFromSetting(int value) noexcept;
	static int widthSetting(Width width) noexcept;

	static bool isSketchSymbol(const Symbol* symbol) noexcept;
	static bool isSketchObject(const Object* object) noexcept;
	static bool isSketchPart(const MapPart* part) noexcept;

	static MapPart* find(Map& map) noexcept;
	static const MapPart* find(const Map& map) noexcept;
	static std::vector<MapPart*> all(Map& map);
	static std::vector<const MapPart*> all(const Map& map);
	static MapPart* findById(Map& map, const QString& id) noexcept;
	static MapPart* create(Map& map, const QString& name,
	                       const QString& owner_id,
	                       const QString& owner_name,
	                       const QDate& created_on);
	static MapPart* ensure(Map& map);
	static int partIndex(const Map& map) noexcept;

	/**
	 * Finds or creates the sketch symbol for a stroke color, width and
	 * optional area fill (invalid color: no fill).
	 */
	static SketchSymbol* findSymbol(
	    Map& map, const QColor& color, Width width,
	    const QColor& fill = {}) noexcept;
	static SketchSymbol* ensureSymbol(
	    Map& map, const QColor& color, Width width,
	    const QColor& fill = {});

	/** The translucent fill of a lasso area drawn in the given color. */
	static QColor lassoFill(const QColor& color);

	/**
	 * Simplifies a sampled stroke to the requested map-coordinate tolerance
	 * while retaining both endpoints.
	 */
	static std::vector<MapCoordF> simplify(
	    const std::vector<MapCoordF>& points, qreal tolerance);

	/**
	 * Returns whether a continuous eraser path comes within tolerance of a
	 * sketch path, including between sparse input events.
	 */
	static bool intersectsStroke(
	    const std::vector<MapCoordF>& eraser,
	    const PathObject& stroke, qreal tolerance);

	/**
	 * Cuts everything within radius (millimeters) of a continuous eraser
	 * path out of a sketch object.
	 *
	 * Returns std::nullopt when the eraser does not touch the object.
	 * Otherwise returns the coordinates of the remaining objects, possibly
	 * none: one open run per remaining stroke piece, or for a filled area a
	 * single coordinate vector of closed parts, holes included. The visible
	 * gap in a stroke is the eraser's width: round caps are accounted for.
	 */
	static std::optional<std::vector<MapCoordVector>> erase(
	    const PathObject& object,
	    const std::vector<MapCoordF>& eraser, qreal radius);
};

}  // namespace OpenOrienteering

#endif
