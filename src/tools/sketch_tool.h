/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#ifndef OPENORIENTEERING_SKETCH_TOOL_H
#define OPENORIENTEERING_SKETCH_TOOL_H

#include <functional>
#include <vector>

#include <QColor>
#include <QPoint>
#include <QPointer>
#include <QRectF>

#include "core/map_coord.h"
#include "core/sketch_layer.h"
#include "tools/tool.h"

class QAction;
class QCursor;
class QKeyEvent;
class QMouseEvent;

namespace OpenOrienteering {

class ActionGridBar;
class MapEditorController;
class MapPart;
class MapWidget;
class UndoManager;

/**
 * Interactive pen, lasso fill and cutting eraser for the seamless vector
 * sketch layer.
 */
class SketchTool final : public MapEditorTool
{
	Q_OBJECT

public:
	SketchTool(MapEditorController* editor, QAction* tool_action);
	~SketchTool() override;

	void setLayer(MapPart* layer, UndoManager* history);
	void setChooseLayerCallback(std::function<void()> callback);

	void init() override;
	const QCursor& getCursor() const override;

	bool mousePressEvent(QMouseEvent* event, const MapCoordF& map_coord,
	                     MapWidget* widget) override;
	bool mouseMoveEvent(QMouseEvent* event, const MapCoordF& map_coord,
	                    MapWidget* widget) override;
	bool mouseReleaseEvent(QMouseEvent* event, const MapCoordF& map_coord,
	                       MapWidget* widget) override;
	bool keyPressEvent(QKeyEvent* event) override;
	void gestureStarted() override;

	void draw(render::OverlaySceneBuilder* painter, MapWidget* widget) override;

private:
	ActionGridBar* makeToolBar();
	void setColor(const QColor& color);
	void setWidth(SketchLayer::Width width);
	void setLassoFilling(bool enabled);
	void finishStroke(MapWidget* widget);
	void eraseUnderEraser();
	void updateDrawingBounds(MapWidget* widget);
	void updateUndoRedoAvailability();
	void undoSketch();
	void redoSketch();

	MapPart* layer = nullptr;
	QPointer<UndoManager> history;
	std::function<void()> choose_layer_callback;
	QPointer<ActionGridBar> widget;
	QPointer<QAction> width_action;
	QPointer<QAction> lasso_action;
	std::vector<std::pair<QColor, QPointer<QAction>>> color_actions;
	QPointer<QAction> undo_action;
	QPointer<QAction> redo_action;

	QColor stroke_color = Qt::black;
	SketchLayer::Width stroke_width = SketchLayer::Width::Medium;
	bool explicit_erasing = false;
	bool lasso_filling = false;
	bool stroke_erasing = false;
	bool dragging = false;
	QRectF map_bbox;
	std::vector<MapCoordF> coords;
	QPoint last_sample_pos;

	/// The eraser radius in map millimeters, fixed when a drag starts.
	qreal eraser_radius = 1.5;

	/// The eraser radius on screen: it cuts finer when zoomed in.
	static constexpr qreal eraser_screen_radius_mm = 2.5;

	Q_DISABLE_COPY(SketchTool)
};

}  // namespace OpenOrienteering

#endif
