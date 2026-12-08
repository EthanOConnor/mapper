/*
 *    Copyright 2012-2020 Kai Pastor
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


#ifndef OPENORIENTEERING_GEOREFERENCING_H
#define OPENORIENTEERING_GEOREFERENCING_H

#include <cmath>
#include <cstddef>
#include <memory>
#include <optional>
#include <vector>

#include <QObject>
#include <QPointF>
#include <QString>
#include <QTransform>

#include "core/latlon.h"
#include "core/map_coord.h"

class QDebug;
class QXmlStreamReader;
class QXmlStreamWriter;
// IWYU pragma: no_forward_declare QPointF

using ProjTransformData = struct PJconsts;
using ProjContextData = struct pj_ctx;

namespace OpenOrienteering {


/**
 * Properties of the coordinate operation which PROJ used for a point.
 */
struct ProjOperationInfo
{
	bool valid = false;     ///< An operation was used.
	bool ballpark = false;  ///< It contains a ballpark (null or offset-only) datum transformation.
	double accuracy = -1;   ///< Accuracy in metres, or negative when unknown.
	QString name;           ///< The operation's name.
	
	/// True for a ballpark operation or one with unknown accuracy.
	bool isImprecise() const noexcept { return valid && (ballpark || accuracy < 0); }
};


/**
 * A utility which encapsulates PROJ API variants and resource management.
 */
struct ProjTransform
{
	ProjTransform() noexcept = default;
	ProjTransform(const ProjTransform&) = delete;
	ProjTransform(ProjTransform&& other) noexcept;
	ProjTransform(const QString& crs_spec);
	/**
	 * Creates a transformation from a specific geographic CRS to the given CRS.
	 *
	 * When geographic_crs_spec is empty, the shared default geographic CRS
	 * (WGS84 ensemble) is used. A non-zero coordinate_epoch (a decimal year,
	 * e.g. 2026.245) is passed to PROJ as the time coordinate, enabling
	 * time-dependent transformations between dynamic and static frames.
	 * With the deprecated PROJ API, both extra arguments are ignored.
	 */
	ProjTransform(const QString& crs_spec, const QString& geographic_crs_spec, double coordinate_epoch);
	~ProjTransform();
	
	ProjTransform& operator=(const ProjTransform& other) = delete;
	ProjTransform& operator=(ProjTransform&& other) noexcept;
	
	/// Create a PROJ CRS object.
	static ProjTransform crs(const QString& crs_spec);
	
	/**
	 * Identifies a CRS specification with an EPSG CRS code.
	 * 
	 * Uses proj_identify, and accepts only a single, unique best match with
	 * a confidence of at least 70%. Returns 0 otherwise.
	 */
	static int identifyEpsgCode(const QString& crs_spec);
	
	/**
	 * Returns the CRS specification as single-line, simplified WKT2:2019,
	 * or an empty string if PROJ cannot parse or export it.
	 */
	static QString compactWkt(const QString& crs_spec);
	
	/**
	 * Returns the EPSG code of the CRS which is exactly equivalent to the
	 * given CRS specification, e.g. 3857 for "ESRI:102100".
	 *
	 * Unlike identifyEpsgCode(), this does not rely on proj_identify's
	 * confidence (which is never 100% across authorities, because names
	 * differ). It accepts only a single, non-deprecated EPSG CRS for which
	 * proj_is_equivalent_to() holds with PJ_COMP_EQUIVALENT, i.e. identical
	 * definitions including axis order, apart from names. Returns 0
	 * otherwise, e.g. for "ESRI:102748", whose false easting differs from
	 * EPSG:2285 by 0.1 mm.
	 */
	static int equivalentEpsgCode(const QString& crs_spec);

	bool isValid() const noexcept;
	/// Returns true if this object is a projected or 2D geographic CRS.
	bool isHorizontalCrs() const;
	bool isGeographic() const;

	/**
	 * Returns true if this CRS object has a dynamic reference frame
	 * (proj_crs_is_dynamic, PROJ >= 9.9; the WGS84 ensemble is not regarded
	 * as dynamic). Always false with older PROJ.
	 */
	bool isDynamicCrs() const;

	QPointF forward(const LatLon& lat_lon, bool* ok) const;
	LatLon inverse(const QPointF& projected, bool* ok) const;
	
	/**
	 * Transforms count points in place, like forward(), using
	 * proj_trans_generic: x holds longitudes and y latitudes on input,
	 * projected coordinates on output. Points which cannot be transformed
	 * become non-finite.
	 */
	void forwardInPlace(double* x, double* y, std::size_t count) const;
	
	/// Like forwardInPlace(), but in the direction of inverse().
	void inverseInPlace(double* x, double* y, std::size_t count) const;
	
	/**
	 * Transforms lat_lon forward, and reports the operation which PROJ
	 * selected for it (proj_trans_get_last_used_operation).
	 */
	ProjOperationInfo probeOperation(const LatLon& lat_lon) const;
	
	/**
	 * For a projected CRS object, determines the meridian convergence (in
	 * degrees) and the grid scale factor (CRS units per metre on the
	 * ellipsoid) of the map projection at lat_lon, using proj_factors.
	 * 
	 * Returns false for other kinds of objects and on errors.
	 */
	bool projectionFactors(const LatLon& lat_lon, double& convergence, double& grid_scale_factor) const;
	
	QString errorText() const;
	
private:
	ProjTransform(ProjTransformData* pj, std::shared_ptr<ProjContextData> context) noexcept;

	ProjTransformData* pj = nullptr;

	/// The PROJ context of pj: the creating thread's, cf. projContext().
	std::shared_ptr<ProjContextData> context;

	/// Coordinate epoch as decimal year, or 0 when unset.
	double coordinate_epoch = 0;

};



/**
 * A Georeferencing defines a mapping between "map coordinates" (as measured on
 * paper) and coordinates in the real world. It provides functions for 
 * converting coordinates from one coordinate system to another.
 *
 * Conversions between map coordinates and "projected coordinates" (flat metric
 * coordinates in a projected coordinate reference system) are made as affine 
 * transformation based on the map scale (principal scale), a scale factor
 * combining grid scale and elevation, the grivation and a defined reference
 * point.
 * 
 * Conversions between projected coordinates and geographic coordinates (here:
 * latitude/longitude for the WGS84 datum) are made based on a specification
 * of the coordinate reference system of the projected coordinates. The actual
 * geographic transformation is done by the PROJ library for geographic 
 * projections. 
 * 
 * Conversions between "map coordinates" and "geographic coordinates" use the
 * projected coordinates as intermediate step.
 *
 * If no geospatial specification of the projected coordinate references system
 * is given, the projected coordinates are regarded as "local coordinates". The
 * georeferencing is "local".
 * 
 * If the georeferencing is local, or if the specification of the coordinate
 * reference system is invalid, coordinates cannot be converted to other
 * geospatial coordinate systems.
 */
class Georeferencing : public QObject  // clazy:exclude=copyable-polymorphic
{
Q_OBJECT

friend QDebug operator<<(QDebug dbg, const Georeferencing& georef);

public:
	/// Georeferencing state
	enum State
	{
		/// Only conversions between map and local projected coordinates are possible.
		Local,
		
		/// Only conversions between map and local projected coordinates are possible,
		/// because the given projected CRS is not usable.
		BrokenGeospatial,
		
		/// All coordinate conversions are possible.
		Geospatial,
	};
	
	
	/**
	 * A shared PROJ specification of a WGS84 geographic CRS.
	 */
	static const QString geographic_crs_spec;

	/**
	 * Identifier of the ITRF2014 geographic frame, cf. setGeographicFrame().
	 */
	static const QString itrf2014_frame_id;
	
	
	/**
	 * @brief Returns the precision of the grid scale factor.
	 * 
	 * The precision is given in number of decimal places,
	 * i.e. digits after the decimal point.
	 */
	static constexpr unsigned int scaleFactorPrecision();
	
	/**
	 * @brief Rounds according to the defined precision of the grid scale factor.
	 * 
	 * @see scaleFactorPrecision();
	 */
	static double roundScaleFactor(double value);
	
	
	/**
	 * @brief Returns the precision of declination/grivation/convergence.
	 * 
	 * The precision is given in number of decimal places,
	 * i.e. digits after the decimal point.
	 * 
	 * All values set as declination or grivation will be rounded to this precisison.
	 */
	static constexpr int declinationPrecision();
	
	/**
	 * @brief Rounds according to the defined precision of declination/grivation/convergence.
	 * 
	 * @see declinationPrecision();
	 */
	static double roundDeclination(double);
	
	
	/** 
	 * Constructs a scale-only georeferencing.
	 */
	Georeferencing();
	
	/** 
	 * Constructs a georeferencing which is a copy of an existing georeferencing.
	 * 
	 * Note: Since QObjects may not be copied, this is better understood as
	 * creating a new object with the same settings.
	 */
	Georeferencing(const Georeferencing& other);
	
	/** 
	 * Cleans up memory allocated by the georeferencing 
	 */
	~Georeferencing() override;
	
	
	/** 
	 * Saves the georeferencing to an XML stream.
	 */
	void save(QXmlStreamWriter& xml) const;
	
	/**
	 * Creates a georeferencing from an XML stream.
	 */
	void load(QXmlStreamReader& xml, bool load_scale_only);
	
	
	/**
	 * Assigns the properties of another Georeferencing to this one.
	 * 
	 * Having this method in a QObject is in contradiction to Qt conventions.
	 * But we really need to assign properties from one object to another,
	 * where each object maintains its own identity. 
	 */
	Georeferencing& operator=(const Georeferencing& other);
	
	
	/**
	 * Returns true if the "projected CRS" is actually geographic.
	 * 
	 * \see proj_angular_output(PJ *, enum PJ_DIRECTION) in PROJ
	 */
	bool isGeographic() const;
	
	
	/**
	 * Returns the georeferencing state.
	 */
	State getState() const noexcept { return state; }
	
	/**
	 * Switches the georeferencing to local state.
	 */
	void setLocalState() { setState(Georeferencing::Local); }
	
protected:
	/**
	 * Sets the georeferencing state.
	 */
	void setState(State value);
	
	
public:
	/**
	 * Returns the principal scale denominator.
	 * 
	 * The principal scale - or representative fraction - is the ratio between
	 * units on the printed map and units on ground.
	 */
	unsigned int getScaleDenominator() const;
	
	/**
	 * Sets the principal scale denominator.
	 */
	void setScaleDenominator(int value);
	
	
	/**
	 * Returns the combined scale factor.
	 *
	 * The combined factor is applied to ground distances to get grid plane
	 * distances. The combined scale factor is the ratio between a length
	 * in the grid and the length on the ground.
	 *
	 * The combined factor incoroprates the grid scale factor and the
	 * auxiliary scale factor.
	 */
	double getCombinedScaleFactor() const;
	
	/**
	 * Sets the combined scale factor.
	 *
	 * \see getCombinedScaleFactor()
	 */
	void setCombinedScaleFactor(double value);
	
	/**
	 * Returns the auxiliary scale factor.
	 * 
	 * The auxiliary scale factor is typically the elevation factor,
	 * i.e. the ratio between ground distance and distance on the ellipsoid.
	 * If the combined scale factor was set using an earlier Mapper
	 * that did not calculate the grid scale factor, then the auxiliary
	 * factor deals with the discrepancy between the distance on the
	 * map and distance on the ellipsoid.
	 * 
	 * Mapper doesn't explicitly deal with other factors (e.g. unit of
	 * measurement). Technically, this property can be used for purposes
	 * other than elevation.
	 */
	double getAuxiliaryScaleFactor() const;
	
	/**
	 * Sets the auxiliary scale factor.
	 * 
	 * \see getAuxiliaryScaleFactor()
	 */
	void setAuxiliaryScaleFactor(double value);
	
	
	/**
	 * Returns the magnetic declination (in degrees).
	 * 
	 * @see setDeclination()
	 */
	double getDeclination() const;
	
	/**
	 * Sets the magnetic declination (in degrees).
	 * 
	 * Magnetic declination is the angle between magnetic north and true north.
	 * In the context of OpenOrienteering Mapper, it is the angle between the 
	 * y axis of map coordinates and the latitude axis of geographic 
	 * coordinates.
	 * 
	 * This will also affect the grivation value and the transformations.
	 */
	void setDeclination(double value);
	
	
	/**
	 * Returns the grivation.
	 * 
	 * @see setGrivation()
	 */
	double getGrivation() const;
	
	/**
	 * Returns the deviation of the grivation from the one given in pre-0.6 files.
	 * 
	 * Only valid immediately after loading a georeferencing from a file.
	 * Returns 0.0 in any other context.
	 * 
	 * Files from Mapper versions before 0.6 may have used any number of decimal
	 * places for grivation. Since version 0.6, grivation is rounded to the
	 * number of decimal places defined by declinationPrecision(). When this
	 * rounding takes place (i.e. only when opening a file which has not been
	 * saved by 0.6 or later), the difference between the original value and the
	 * rounded value is temporarily provided by this function. This value can be
	 * used to for correcting dependent data. Any changes to declination or
	 * grivation will invalidate this value.
	 * 
	 * @see getGrivation()
	 * @see declinationPrecision()
	 */
	double getGrivationError() const;
	
	/**
	 * Sets the grivation (in degrees).
	 * 
	 * Grivation is the angle between magnetic north and grid north. 
	 * In the context of OpenOrienteering Mapper, it is the angle between the y
	 * axes of map coordinates and projected coordinates.
	 * 
	 * This will also affect the declination value and the transformations.
	 */
	void setGrivation(double value);
	
	
	/**
	 * Returns the map coordinates of the reference point.
	 */
	MapCoord getMapRefPoint() const;
	
	/**
	 * Defines the map coordinates of the reference point.
	 * 
	 * This will <b>not</b> update the map and geographic coordinates of the reference point.
	 */
	void setMapRefPoint(const MapCoord& point);
	
	
	/**
	 * Returns the projected coordinates of the reference point.
	 */
	QPointF getProjectedRefPoint() const;
	
	/**
	 * Defines the projected coordinates of the reference point.
	 * 
	 * This may trigger changes of the geographic coordinates of the reference
	 * point, the convergence, the grivation, the transformations, and the
	 * scale factors.
	 */
	void setProjectedRefPoint(const QPointF& point, bool update_grivation = true, bool update_scale_factor = true);
	
	
	/**
	 * Returns the unique id of the projected CRS.
	 */
	QString getProjectedCRSId() const;
	
	/** 
	 * Returns the name of the coordinate reference system (CRS) of the
	 * projected coordinates.
	 */
	QString getProjectedCRSName() const;
	
	/** 
	 * Returns the name of the projected coordinates.
	 */
	QString getProjectedCoordinatesName() const;
	
	/**
	 * Returns the array of projected crs parameter values.
	 */
	const std::vector<QString>& getProjectedCRSParameters() const;
	
	/** 
	 * Returns the specification of the coordinate reference system (CRS) of the
	 * projected coordinates
	 * @return a PROJ specification of the CRS
	 */
	QString getProjectedCRSSpec() const { return projected_crs_spec; }
	
	/**
	 * Sets the coordinate reference system (CRS) of the projected coordinates.
	 * 
	 * This will not touch any of the reference points, the declination, the
	 * grivation. It is up to the user to decide how to reestablish a valid
	 * configuration of geographic reference point, projected reference point,
	 * declination and grivation.
	 * 
	 * If the spec is an empty (zero-length) string, the georeferencing will
	 * be in Local state when this function returns. In all other case, it will
	 * be either in Geospatial or BrokenGeospatial state.
	 * 
	 * @param id  an identifier
	 * @param spec the PROJ specification of the CRS
	 * @param params parameter values (ignore for empty spec)
	 * @return true if the specification is valid or empty, false otherwise
	 */
	bool setProjectedCRS(const QString& id, QString spec, std::vector< QString > params = std::vector<QString>());
	
	/**
	 * Sets the projected CRS, together with an enhanced specification of
	 * the same CRS.
	 * 
	 * The spec remains the "legacy" specification: it is saved exactly as
	 * older versions of Mapper write and read it, e.g. "+init=epsg:6596" from
	 * the EPSG template or a PROJ.4 string from OGR. The enhanced spec, e.g.
	 * "EPSG:6596" or single-line WKT2, is what this version uses for the
	 * transformation between geographic and projected coordinates. It is
	 * saved where older versions skip and drop it, and in the map notes
	 * record (cf. frameNotesRecord()).
	 * 
	 * The enhanced spec is ignored (cleared) when it is empty, longer than
	 * maxEnhancedCRSSpecLength() in the notes record, when it does not give
	 * a valid transformation, or when the legacy spec is substituted
	 * because of a known PROJ issue. The legacy spec is used then.
	 * 
	 * Changing the projected CRS by the three-argument variant clears the
	 * enhanced spec.
	 */
	bool setProjectedCRS(const QString& id, QString spec, std::vector< QString > params, QString enhanced_spec);
	
	/**
	 * Returns the enhanced specification of the projected CRS, or an empty
	 * string, cf. setProjectedCRS().
	 */
	QString getEnhancedCRSSpec() const { return enhanced_crs_spec; }
	
	/**
	 * Returns the specification which the transformation between geographic
	 * and projected coordinates is based on: the enhanced spec if set, or
	 * else the (legacy) projected CRS spec.
	 */
	QString getEffectiveCRSSpec() const;
	
	/**
	 * Returns "EPSG:n" for a legacy spec "+init=epsg:n" (as produced by the
	 * EPSG CRS template), or an empty string.
	 */
	static QString epsgSpecForInitSpec(const QString& spec);
	
	/**
	 * The maximum length of the enhanced spec in the notes record.
	 * 
	 * The record is visible in the map notes of older versions, so it is
	 * kept bounded. Longer specs are not used.
	 */
	static constexpr int maxEnhancedCRSSpecLength() { return 2048; }
	
	/**
	 * Calculates the convergence at the reference point.
	 * 
	 * The convergence is the angle between grid north and true north.
	 * In case of deformation, convergence varies with direction; this is an average.
	 * 
	 * @return zero for a local georeferencing, or a calculated approximation
	 */
	double getConvergence() const;
	
	/**
	 * Returns the grid scale factor at the reference point, in projected
	 * CRS units per metre on the ellipsoid (unrounded).
	 * 
	 * @return 1.0 for a local georeferencing
	 */
	double getGridScaleFactor() const { return grid_scale_factor; }
	
	
	/**
	 * Returns the identifier of the geographic frame, or an empty string.
	 *
	 * An empty string means the legacy behaviour: geographic coordinates are
	 * treated as referring to the WGS84 datum ensemble, and PROJ may resolve
	 * transformations to other datums with low-accuracy (ballpark) operations.
	 */
	QString getGeographicFrame() const { return geographic_frame; }

	/**
	 * Returns the coordinate epoch as a decimal year, or 0 when unset.
	 */
	double getCoordinateEpoch() const { return coordinate_epoch; }

	/**
	 * Returns true when geographic coordinates refer to a dynamic geographic
	 * frame, but no coordinate epoch is set.
	 *
	 * Such georeferencings (e.g. from files which store a frame without an
	 * epoch) remain usable: PROJ evaluates time-dependent operations at their
	 * reference epoch, exactly as before. This is informative only.
	 *
	 * With PROJ >= 9.9, proj_crs_is_dynamic decides whether the frame's CRS
	 * or the projected CRS is dynamic. With older PROJ, any frame counts as
	 * dynamic (ITRF2014, the only supported frame, is). Always false in the
	 * legacy WGS84 mode (no frame) and for non-geospatial georeferencings.
	 */
	bool isCoordinateEpochUnknown() const;

	/**
	 * Returns a user-visible note when isCoordinateEpochUnknown() is true,
	 * or an empty string otherwise.
	 */
	QString coordinateEpochNote() const;

	/**
	 * Creates the transformation between geographic and projected coordinates
	 * which a georeferencing with the given projected CRS specification,
	 * geographic frame and coordinate epoch uses.
	 * 
	 * This allows other threads to create their own copy of the
	 * transformation of a georeferencing.
	 */
	static ProjTransform makeProjTransform(const QString& projected_crs_spec, const QString& geographic_frame, double coordinate_epoch);

	/**
	 * Sets the geographic frame and coordinate epoch of geographic coordinates.
	 *
	 * When the frame is itrf2014_frame_id, geographic coordinates (from GPX
	 * files, GNSS receivers, etc.) are interpreted as ITRF2014 coordinates at
	 * the given coordinate epoch (a decimal year, e.g. 2026.245). This makes
	 * PROJ apply accurate time-dependent datum transformations to projected
	 * CRS based on other datums (e.g. NAD83(2011) state plane), instead of
	 * the ballpark WGS84 ensemble shortcut.
	 *
	 * An empty frame restores the legacy WGS84 ensemble interpretation;
	 * the epoch should be 0 then.
	 *
	 * Like setProjectedCRS(), this does not touch the reference points: the
	 * changed projection leaves their geographic and projected coordinates
	 * inconsistent. It is up to the caller to reestablish a consistent
	 * configuration, e.g. via setGeographicRefPoint().
	 */
	void setGeographicFrame(const QString& frame_id, double epoch);

	/**
	 * A record of the enhanced georeferencing which survives older versions
	 * of Mapper.
	 *
	 * Older versions drop the frame and epoch attributes and the enhanced
	 * CRS spec when they save a file, but they keep the map notes verbatim.
	 * When a frame or an enhanced CRS spec is set, the file format therefore
	 * also appends a one-line record to the notes (cf. frameNotesRecord()).
	 * On loading, the record is removed from the notes again, and it is
	 * applied only if it is still consistent with the georeferencing which
	 * the older version saved (cf. restoreFromNotesRecord()).
	 */
	struct FrameNotesRecord
	{
		QString frame;      ///< Geographic frame id, e.g. itrf2014_frame_id, or empty
		double epoch = 0;   ///< Coordinate epoch as decimal year, or 0
		LatLon ref_point;   ///< Geographic reference point, in the enhanced interpretation
		QString crs;        ///< Enhanced CRS spec, or empty
		QString legacy_fingerprint;  ///< Fingerprint of the legacy spec (with crs)
		QPointF projected_ref_point; ///< Projected reference point (with crs)
	};

	/**
	 * Returns the notes line which records the geographic frame and the
	 * enhanced CRS spec, or an empty string when neither is set or the
	 * georeferencing is not geospatial.
	 */
	QString frameNotesRecord() const;

	/**
	 * Removes a georeferencing record from the given map notes.
	 *
	 * Returns the parsed record if the notes contained a valid one.
	 * The notes are left unchanged if they contain no record.
	 */
	static std::optional<FrameNotesRecord> takeFrameNotesRecord(QString& notes);

	/**
	 * Restores the geographic frame and the enhanced CRS spec from a notes
	 * record if it is consistent.
	 *
	 * An enhanced CRS spec is consistent when the fingerprint of the legacy
	 * spec and the projected reference point still match this
	 * georeferencing. A geographic frame is consistent when, under the
	 * recorded frame and epoch (and the enhanced CRS spec, if any), the
	 * record's reference point maps to this georeferencing's projected
	 * reference point within a few centimeters. An older version which
	 * changed the reference point or the projected CRS breaks this
	 * consistency, and the legacy interpretation is kept entirely.
	 *
	 * Returns true if the record was applied.
	 */
	bool restoreFromNotesRecord(const FrameNotesRecord& record);

	/**
	 * Returns the fingerprint of a legacy CRS spec, as used in the notes
	 * record.
	 */
	static QString legacyCRSFingerprint(const QString& spec);

	/**
	 * Returns the geographic coordinates of the reference point.
	 */
	LatLon getGeographicRefPoint() const;
	
	/**
	 * Defines the geographic coordinates of the reference point.
	 * 
	 * This may trigger changes of the projected coordinates of the reference
	 * point, the convergence, the grivation, the transformations, and the
	 * scale factors.
	 */
	void setGeographicRefPoint(LatLon lat_lon, bool update_grivation = true, bool update_scale_factor = true);
	
	
	/** 
	 * Transforms map (paper) coordinates to projected coordinates.
	 */
	QPointF toProjectedCoords(const MapCoord& map_coords) const;
	
	/**
	 * Transforms map (paper) coordinates to projected coordinates.
	 */
	QPointF toProjectedCoords(const MapCoordF& map_coords) const;
	
	/**
	 * Transforms projected coordinates to map (paper) coordinates.
	 */
	MapCoord toMapCoords(const QPointF& projected_coords) const;
	
	/**
	 * Transforms projected coordinates to map (paper) coordinates.
	 */
	MapCoordF toMapCoordF(const QPointF& projected_coords) const;
	
	
	/**
	 * Transforms map (paper) coordinates to geographic coordinates (lat/lon).
	 */
	LatLon toGeographicCoords(const MapCoordF& map_coords, bool* ok = 0) const;
	
	/**
	 * Transforms CRS coordinates to geographic coordinates (lat/lon).
	 */
	LatLon toGeographicCoords(const QPointF& projected_coords, bool* ok = 0) const;
	
	/**
	 * Transforms geographic coordinates (lat/lon) to CRS coordinates.
	 */
	QPointF toProjectedCoords(const LatLon& lat_lon, bool* ok = 0) const;
	
	/**
	 * Transforms geographic coordinates (lat/lon) to map coordinates.
	 */
	MapCoord toMapCoords(const LatLon& lat_lon, bool* ok = nullptr) const;
	
	/**
	 * Transforms geographic coordinates (lat/lon) to map coordinates.
	 */
	MapCoordF toMapCoordF(const LatLon& lat_lon, bool* ok = nullptr) const;
	
	
	/**
	 * Transforms map coordinates from the other georeferencing to
	 * map coordinates of this georeferencing, if possible. 
	 */
	MapCoordF toMapCoordF(const Georeferencing* other, const MapCoordF& map_coords, bool* ok = nullptr) const;
	
	
	/**
	 * Returns the current error text.
	 */
	QString getErrorText() const;
	
	/**
	 * Returns the coordinate operation which PROJ uses between geographic
	 * and projected coordinates at the geographic reference point.
	 * 
	 * In particular, this reveals when the operation from a precise
	 * geographic frame is only a ballpark transformation, or of unknown
	 * accuracy. The result is informative only; it never changes the
	 * georeferencing.
	 */
	ProjOperationInfo getGeographicOperation() const;
	
	/**
	 * Converts a value from radians to degrees.
	 */
	static double radToDeg(double val);
	
	/**
	 * Converts a value from degrees to radians.
	 */
	static double degToRad(double val);
	
	/**
	 * Converts a value from degrees to a D°M'S" string.
	 */
	static QString degToDMS(double val);
	
	
	/**
	 * Updates the transformation parameters between map coordinates and 
	 * projected coordinates. This depends on the map and projected
	 * reference point coordinates, the grivation, the scale, and the
	 * combined scale factor.
	 */
	void updateTransformation();
	
	/**
	 * Updates the combined scale factor.
	 *
	 * The new value is calculated from the grid scale factor and
	 * auxiliary scale factor, overriding the present combined_scale_factor
	 * value.
	 */
	void updateCombinedScaleFactor();
	
	/**
	 * Initializes the auxiliary scale factor.
	 *
	 * The new value is calculated from the combined scale factor
	 * and grid scale factor, overriding the present auxiliary_scale_factor
	 * value.
	 */
	void initAuxiliaryScaleFactor();
	
	/**
	 * Updates the grivation. 
	 * 
	 * The new value is calculated from the declination and the convergence.
	 * For a local georeferencing, the convergence is zero, and grivation
	 * is set to the same value as declination.
	 */
	void updateGrivation();
	
	/**
	 * Initializes the declination.
	 * 
	 * The new value is calculated from the grivation and the convergence.
	 * For a local georeferencing, the convergence is zero, and declination
	 * is set to the same value as grivation.
	 */
	void initDeclination();

	/**
	 * Updates convergence and grid scale factor.
	 *
	 * The new values are calculated from the CRS and the geographic reference
	 * point.
	 */
	void updateGridCompensation();
	
	/**
	 * Sets the transformation matrix from map coordinates to projected
	 * coordinates directly. 
	 */
	void setTransformationDirectly(const QTransform& transform);
	
	
	const QTransform& mapToProjected() const;
	
	const QTransform& projectedToMap() const;
	
	
signals:
	/**
	 * Indicates a change of the state property.
	 */
	void stateChanged();
	
	/**
	 * Indicates a change to the transformation rules between map coordinates
	 * and projected coordinates.
	 */
	void transformationChanged();
	
	/**
	 * Indicates a change to the projection rules between geographic coordinates
	 * and projected coordinates.
	 */
	void projectionChanged();
	
	/**
	 * Indicates a change of the declination.
	 * 
	 * The declination has no direct influence on projection or transformation.
	 * That's why there is an independent signal.
	 */
	void declinationChanged();
	
	/**
	 * Indicates a change of the "auxiliary scale factor", as presented in
	 * the georeferencing dialog.
	 *
	 * The "auxiliary scale factor" has no direct influence on projection
	 * or transformation. That's why there is an independent signal.
	 */
	void auxiliaryScaleFactorChanged();
	
	
private:
	void setScaleFactors(double combined_scale_factor, double auxiliary_scale_factor);
	void setDeclinationAndGrivation(double declination, double grivation);

	/// Creates the projection for the current CRS spec, frame and epoch.
	ProjTransform makeProjTransform() const;
	
	/// Sets the enhanced CRS spec and updates the transformation, keeping
	/// everything else. Returns false (leaving the enhanced spec empty) if
	/// the spec cannot be used.
	bool applyEnhancedCRSSpec(const QString& spec);
	
	State state;
	
	unsigned int scale_denominator;
	double combined_scale_factor;
	double auxiliary_scale_factor;
	
	/**
	 * This is the scale factor from true distance to grid distance.
	 * 
	 * In case of deformation, the scale factor varies with direction and this is an average.
	 * 
	 * \see updateGridCompensation()
	 */
	double grid_scale_factor;

	double declination;
	double grivation;
	double grivation_error;
	
	/**
	 * This is the angle between true azimuth and grid azimuth.
	 * 
	 * In case of deformation, the convergence varies with direction and this is an average.
	 * 
	 * \see updateGridCompensation()
	 */
	double convergence;
	
	MapCoord map_ref_point;
	
	QPointF projected_ref_point;
	
	QTransform from_projected;
	QTransform to_projected;
	
	/// Projected CRS id, used for lookup in the CRS registry.
	/// If the spec is directly entered as string, the id is empty.
	QString projected_crs_id;
	QString projected_crs_spec;
	std::vector< QString > projected_crs_parameters;
	
	/// Enhanced spec of the projected CRS (e.g. "EPSG:6596" or WKT2), or
	/// empty. When set, the transformation uses it instead of
	/// projected_crs_spec, which remains the legacy spec for older versions.
	QString enhanced_crs_spec;

	/// Geographic frame id (e.g. itrf2014_frame_id), or empty for the
	/// legacy WGS84 ensemble interpretation. Declared before proj_transform
	/// because the transformation is constructed from frame and epoch.
	QString geographic_frame;

	/// Coordinate epoch as decimal year, or 0 when unset.
	double coordinate_epoch = 0;

	ProjTransform proj_transform;
	
	LatLon geographic_ref_point;
	
};

/**
 * Dumps a Georeferencing to the debug output.
 * 
 * Note that this requires a *reference*, not a pointer.
 */
QDebug operator<<(QDebug dbg, const Georeferencing &georef);



//### Georeferencing inline code ###

inline
constexpr unsigned int Georeferencing::scaleFactorPrecision()
{
	return 6u;
}

inline
double Georeferencing::roundScaleFactor(double value)
{
	// This must match the implementation in scaleFactorPrecision().
	return floor(value*1000000.0+0.5)/1000000.0;
}

inline
constexpr int Georeferencing::declinationPrecision()
{
	// This must match the implementation in roundDeclination().
	return 2;
}

inline
double Georeferencing::roundDeclination(double value)
{
	// This must match the implementation in declinationPrecision().
	return floor(value*100.0+0.5)/100.0;
}

inline
unsigned int Georeferencing::getScaleDenominator() const
{
	return scale_denominator;
}

inline
double Georeferencing::getCombinedScaleFactor() const
{
	return combined_scale_factor;
}

inline
double Georeferencing::getAuxiliaryScaleFactor() const
{
	return auxiliary_scale_factor;
}

inline
double Georeferencing::getDeclination() const
{
	return declination;
}

inline
double Georeferencing::getGrivation() const
{
	return grivation;
}

inline
double Georeferencing::getGrivationError() const
{
	return grivation_error;
}

inline
MapCoord Georeferencing::getMapRefPoint() const
{
	return map_ref_point;
}

inline
QPointF Georeferencing::getProjectedRefPoint() const
{
	return projected_ref_point;
}

inline
QString Georeferencing::getProjectedCRSId() const
{
	return projected_crs_id;
}

inline
const std::vector<QString>& Georeferencing::getProjectedCRSParameters() const
{
	return projected_crs_parameters;
}

inline
LatLon Georeferencing::getGeographicRefPoint() const
{
	return geographic_ref_point;
}


}  // namespace OpenOrienteering

#endif
