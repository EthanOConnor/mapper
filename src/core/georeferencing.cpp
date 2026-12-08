/*
 *    Copyright 2012-2021, 2026 Kai Pastor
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


#include "georeferencing.h"

#include <algorithm>
#include <cmath> // IWYU pragma: keep
#include <iterator>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <QtGlobal>
#include <QtMath>
#include <QtNumeric>
#include <QByteArray>
#include <QCryptographicHash>
#include <QDebug>
#include <QDir> // IWYU pragma: keep
#include <QFileInfo>
#include <QLatin1String>
#include <QLocale>
#include <QPoint>
#include <QRegularExpression>
#include <QSignalBlocker>
#include <QStandardPaths> // IWYU pragma: keep
#include <QStringView>
#include <QThread>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>

#  include <proj.h>

#include "mapper_config.h" // IWYU pragma: keep
#include "core/crs_template.h"
#include "fileformats/file_format.h"
#include "fileformats/xml_file_format.h"
#include "util/xml_stream_util.h"

#ifdef MAPPER_USE_GDAL
#  include "gdal/gdal_manager.h"  // IWYU pragma: keep
#endif


// ### A namespace which collects various string constants of type QLatin1String. ###

namespace literal
{
	static const QLatin1String georeferencing("georeferencing");
	
	static const QLatin1String scale("scale");
	static const QLatin1String grid_scale_factor{"grid_scale_factor"};
	static const QLatin1String auxiliary_scale_factor{"auxiliary_scale_factor"};
	static const QLatin1String declination("declination");
	static const QLatin1String grivation("grivation");
	
	static const QLatin1String ref_point("ref_point");
	static const QLatin1String ref_point_deg("ref_point_deg");
	static const QLatin1String projected_crs("projected_crs");
	static const QLatin1String geographic_crs("geographic_crs");
	static const QLatin1String spec("spec");
	static const QLatin1String parameter("parameter");
	
	static const QLatin1String x("x");
	static const QLatin1String y("y");
	
	static const QLatin1String id("id");
	static const QLatin1String language("language");
	
	static const QLatin1String lat("lat");
	static const QLatin1String lon("lon");
	
	static const QLatin1String proj_4("PROJ.4");
	static const QLatin1String geographic_coordinates("Geographic coordinates");

	static const QLatin1String frame("frame");
	static const QLatin1String epoch("epoch");
	static const QLatin1String frame_ref_point_deg("frame_ref_point_deg");
	static const QLatin1String enhanced_spec("enhanced_spec");
	static const QLatin1String proj("PROJ");
}



namespace OpenOrienteering {

namespace
{
#ifdef Q_OS_ANDROID
	/**
	 * Maintains and returns the cache directory for PROJ resource files.
	 * 
	 * PROJ resources may change with different versions of Mapper.
	 * This function creates the directory if it is missing,
	 * but also resets it on Mapper version changes.
	 */
	QDir ensureProjCacheDirectory()
	{
		auto cache = QDir(QStandardPaths::writableLocation(QStandardPaths::CacheLocation));
		auto const proj = QStringLiteral("proj");
		auto const version_filename = QStringLiteral("proj/org.openorienteering.mapper");
		if (cache.exists(proj))
		{
			QFile version_file(cache.filePath(version_filename));
			if (!version_file.open(QIODevice::ReadOnly)
			    || version_file.readAll() != APP_VERSION)
			{
				qDebug("PROJ cache version mismatch");
				auto proj_dir = cache;
				if (!proj_dir.cd(proj) || !proj_dir.removeRecursively())
					qDebug("Failed to remove PROJ cache");
			}
		}
		if (!cache.exists(proj))
		{
			qDebug("Creating PROJ cache, version '" APP_VERSION "'");
			if (cache.mkpath(proj))
			{
				QFile version_file(cache.filePath(version_filename));
				if (!version_file.open(QIODevice::WriteOnly)
				    || version_file.write(APP_VERSION) != qint64(qstrlen(APP_VERSION)))
				{
					qDebug("Failed to write PROJ cache version file");
				}
			}
			else
			{
				qDebug("Could not create a PROJ cache");
			}
		}
		
		cache.cd(proj);
		return cache;
	}
	
	/**
	 * Provides a cache directory for PROJ resource files.
	 */
	const QDir& projCacheDirectory()
	{
		static auto const dir = ensureProjCacheDirectory();
		return dir;
	}
	
	/**
	 * Ensures PROJ resource file availability in the cache directory.
	 * 
	 * This function implements the interface required by
	 * proj_context_set_file_finder().
	 * 
	 * This functions checks if the requested file name is available in the
	 * cache directory. If not, it tries to copy the file from the proj
	 * subfolder of the assets folder to this temporary directory.
	 * 
	 * It always returns nullptr, letting PROJ find the file in the cache
	 * directory via the configured search path.
	 */
	extern "C"
	const char* projFileHelperAndroid(PJ_CONTEXT* /*ctx*/, const char* name, void* /*user_data*/)
	{
		auto const& cache = projCacheDirectory();
		if (cache.exists())
		{
			auto const name_string = QString::fromUtf8(name);
			auto const path = cache.filePath(name_string);
			if (!QFile::exists(path)
			    && !QFile::copy(QLatin1String("assets:/proj/") + name_string, path))
			{
				qDebug("Could not provide projection data file '%s'", name);
			}
		}
		return nullptr;
	}
#endif
	
	
	/** Helper for PROJ initialization.
	 *
	 * Determines Mapper's PROJ settings once, and applies them to the default
	 * PROJ context and to each per-thread context, cf. projContext().
	 */
	class ProjSetup
	{
	public:
		ProjSetup()
		{
#if defined(Q_OS_ANDROID)
			auto proj_data = QFileInfo(projCacheDirectory().path());
#else
			auto proj_data = QFileInfo(QLatin1String("data:/proj"));
#endif  // defined(Q_OS_ANDROID)
			if (proj_data.exists())
			{
				location = proj_data.absoluteFilePath().toLocal8Bit();
				search_paths[0] = location.constData();
#if defined(MAPPER_USE_GDAL)// && !defined(QT_TESTLIB_LIB)
				GdalManager::setProjSearchPaths(search_paths);
#endif
			}
			apply(PJ_DEFAULT_CTX);
		}
		
		ProjSetup(const ProjSetup&) = delete;
		ProjSetup& operator=(const ProjSetup&) = delete;
		
		/// Applies Mapper's settings to the given PROJ context.
		void apply(PJ_CONTEXT* ctx) const
		{
			proj_context_use_proj4_init_rules(ctx, 1);
#if defined(Q_OS_ANDROID)
			proj_log_func(ctx, nullptr, [](void* /*unused*/, int /*unused*/, const char *msg) {
				qDebug("%s", msg);
			});
			// Register file finder function needed by Proj.4
			proj_context_set_file_finder(ctx, &projFileHelperAndroid, nullptr);
#endif  // defined(Q_OS_ANDROID)
			if (search_paths[0])
				proj_context_set_search_paths(ctx, 1, search_paths);
		}
		
	private:
		QByteArray location;
		const char* search_paths[2] = { nullptr, nullptr };
	};
	
	const ProjSetup& projSetup()
	{
		static const ProjSetup setup;
		return setup;
	}
	
	/**
	 * Returns the PROJ context for the calling thread.
	 * 
	 * PROJ requires all operations within a context to be performed in the
	 * same thread. The main (GUI) thread keeps using the default context;
	 * every other thread gets its own context, set up like the default one.
	 * Objects created in it share its ownership, so that the context outlives
	 * them even after the thread ends.
	 */
	std::shared_ptr<PJ_CONTEXT> projContext()
	{
		thread_local auto const context = []() -> std::shared_ptr<PJ_CONTEXT> {
			auto const& setup = projSetup();
			if (QThread::isMainThread())
				return { PJ_DEFAULT_CTX, [](PJ_CONTEXT* /*unused*/) {} };
			auto* ctx = proj_context_create();
			if (!ctx)
				return { PJ_DEFAULT_CTX, [](PJ_CONTEXT* /*unused*/) {} };
			setup.apply(ctx);
			return { ctx, [](PJ_CONTEXT* ctx) { proj_context_destroy(ctx); } };
		}();
		return context;
	}
	
	
	/**
	 * List of substitutions for specifications which are known to be broken in PROJ.
	 */
	const char* spec_substitutions[][2] = {
	    // #542, S-JTSK (Greenwich) / Krovak East North
	    { "+init=epsg:5514", "+proj=krovak"
	                         " +lat_0=49.5 +lon_0=24.83333333333333"
	                         " +alpha=30.28813972222222 +k=0.9999"
	                         " +x_0=0 +y_0=0"
	                         " +ellps=bessel"
	                         " +pm=greenwich"
	                         " +towgs84=542.5,89.2,456.9,5.517,2.275,5.516,6.96"
	                         " +units=m"
	                         " +no_defs"
	    },
	};


	/**
	 * Returns the PROJ specification of the geographic CRS for a frame id.
	 *
	 * An empty frame id selects the legacy WGS84 ensemble specification.
	 */
	QString geographicCrsSpecForFrame(const QString& frame_id)
	{
		if (frame_id == Georeferencing::itrf2014_frame_id)
			return QStringLiteral("EPSG:9000");  // ITRF2014 geographic 2D
		return Georeferencing::geographic_crs_spec;
	}


}  // namespace



//### ProjTransform ###


namespace {

QByteArray withTypeCrs(QByteArray crs_spec_utf8)
{
	if ((crs_spec_utf8.startsWith("+proj=") || crs_spec_utf8.startsWith("+init="))
	    && !crs_spec_utf8.contains("+type=crs"))
	{
		crs_spec_utf8.append(" +type=crs");
	}
	return crs_spec_utf8;
}

}

ProjTransform::ProjTransform(ProjTransformData* pj, std::shared_ptr<ProjContextData> context) noexcept
: pj{pj}
, context{std::move(context)}
{}

ProjTransform::ProjTransform(ProjTransform&& other) noexcept
{
	operator=(std::move(other));
}

ProjTransform::ProjTransform(const QString& crs_spec)
{
	if (crs_spec.isEmpty())
		return;

	// CRS objects belong to the calling thread's context.
	thread_local auto const geographic_crs = crs(Georeferencing::geographic_crs_spec);
	auto const projected_crs = crs(crs_spec);
	static const char* const options[] = {"AUTHORITY=any", nullptr};
	context = projContext();
	pj = proj_create_crs_to_crs_from_pj(context.get(), geographic_crs.pj, projected_crs.pj, nullptr, options);
	if (pj)
	{
		auto normalized = ProjTransform{proj_normalize_for_visualization(context.get(), pj), context};
		std::swap(pj, normalized.pj);
	}
}

ProjTransform::ProjTransform(const QString& crs_spec, const QString& geographic_crs_spec, double coordinate_epoch)
: coordinate_epoch{coordinate_epoch}
{
	if (crs_spec.isEmpty())
		return;

	// CRS objects belong to the calling thread's context.
	thread_local auto const default_geographic_crs = crs(Georeferencing::geographic_crs_spec);
	auto const source_crs = geographic_crs_spec.isEmpty() ? ProjTransform{} : crs(geographic_crs_spec);
	auto const projected_crs = crs(crs_spec);
	// With a specific geographic frame, rely on the default authority policy:
	// AUTHORITY=any may select third-party variants of datum transformations
	// (e.g. ESRI operations fixed to a reference epoch) which silently ignore
	// the coordinate epoch.
	static const char* const any_authority_options[] = {"AUTHORITY=any", nullptr};
	auto const* options = geographic_crs_spec.isEmpty() ? any_authority_options : nullptr;
	context = projContext();
	pj = proj_create_crs_to_crs_from_pj(context.get(),
	                                    source_crs.isValid() ? source_crs.pj : default_geographic_crs.pj,
	                                    projected_crs.pj, nullptr, options);
	if (pj)
	{
		auto normalized = ProjTransform{proj_normalize_for_visualization(context.get(), pj), context};
		std::swap(pj, normalized.pj);
	}
}

ProjTransform::~ProjTransform()
{
	if (pj)
		proj_destroy(pj);
}

ProjTransform& ProjTransform::operator=(ProjTransform&& other) noexcept
{
	std::swap(pj, other.pj);
	std::swap(context, other.context);
	std::swap(coordinate_epoch, other.coordinate_epoch);
	return *this;
}

// static
ProjTransform ProjTransform::crs(const QString& crs_spec)
{
	ProjTransform result;
	result.context = projContext();
	auto crs_spec_utf8 = withTypeCrs(crs_spec.toUtf8().trimmed());
	result.pj = proj_create(result.context.get(), crs_spec_utf8.constData());
	return result;
}

// static
int ProjTransform::identifyEpsgCode(const QString& crs_spec)
{
	auto const object = crs(crs_spec);
	if (!object.isValid())
		return 0;
	
	auto* ctx = object.context.get();
	auto* candidate = object.pj;
	auto source = ProjTransform{};
	if (proj_get_type(candidate) == PJ_TYPE_BOUND_CRS)
	{
		// E.g. from +towgs84: identify the CRS which is bound.
		source = ProjTransform{proj_get_source_crs(ctx, candidate), object.context};
		candidate = source.pj;
	}
	if (!candidate)
		return 0;
	
	int* confidence = nullptr;
	auto* matches = proj_identify(ctx, candidate, "EPSG", nullptr, &confidence);
	int code = 0;
	if (matches)
	{
		// The list is sorted by decreasing confidence.
		auto const count = proj_list_get_count(matches);
		if (count > 0 && confidence[0] >= 70
		    && (count == 1 || confidence[1] < confidence[0]))
		{
			auto const match = ProjTransform{proj_list_get(ctx, matches, 0), object.context};
			if (match.isValid())
			{
				auto const* auth = proj_get_id_auth_name(match.pj, 0);
				auto const* id = proj_get_id_code(match.pj, 0);
				if (auth && id && qstrcmp(auth, "EPSG") == 0)
					code = QByteArray(id).toInt();
			}
		}
		proj_list_destroy(matches);
	}
	proj_int_list_destroy(confidence);
	return code;
}

// static
QString ProjTransform::compactWkt(const QString& crs_spec)
{
	auto const object = crs(crs_spec);
	if (!object.isValid())
		return {};
	static const char* const options[] = { "MULTILINE=NO", nullptr };
	auto const* wkt = proj_as_wkt(object.context.get(), object.pj, PJ_WKT2_2019_SIMPLIFIED, options);
	return wkt ? QString::fromUtf8(wkt) : QString{};
}

// static
int ProjTransform::equivalentEpsgCode(const QString& crs_spec)
{
	auto const object = crs(crs_spec);
	if (!object.isValid() || !proj_is_crs(object.pj))
		return 0;

	auto* ctx = object.context.get();
	int* confidence = nullptr;
	auto* matches = proj_identify(ctx, object.pj, "EPSG", nullptr, &confidence);
	int code = 0;
	if (matches)
	{
		auto const count = proj_list_get_count(matches);
		for (int i = 0; i < count; ++i)
		{
			auto const match = ProjTransform{proj_list_get(ctx, matches, i), object.context};
			if (!match.isValid()
			    || proj_is_deprecated(match.pj)
			    || !proj_is_equivalent_to_with_ctx(ctx, object.pj, match.pj, PJ_COMP_EQUIVALENT))
				continue;
			auto const* auth = proj_get_id_auth_name(match.pj, 0);
			auto const* id = proj_get_id_code(match.pj, 0);
			if (!auth || !id || qstrcmp(auth, "EPSG") != 0)
				continue;
			auto const candidate = QByteArray(id).toInt();
			if (candidate <= 0 || (code != 0 && code != candidate))
			{
				code = 0;  // ambiguous
				break;
			}
			code = candidate;
		}
		proj_list_destroy(matches);
	}
	proj_int_list_destroy(confidence);
	return code;
}

bool ProjTransform::isValid() const noexcept
{
	return pj != nullptr;
}

bool ProjTransform::isDynamicCrs() const
{
#if PROJ_VERSION_MAJOR > 9 || (PROJ_VERSION_MAJOR == 9 && PROJ_VERSION_MINOR >= 9)
	return pj && proj_crs_is_dynamic(context.get(), pj) != 0;
#else
	return false;
#endif
}

bool ProjTransform::isHorizontalCrs() const
{
	auto const type = pj ? proj_get_type(pj) : PJ_TYPE_UNKNOWN;
	return type == PJ_TYPE_PROJECTED_CRS || type == PJ_TYPE_GEOGRAPHIC_2D_CRS;
}

bool ProjTransform::isGeographic() const
{
	auto type = pj ? proj_get_type(pj) : PJ_TYPE_UNKNOWN;
	if (type == PJ_TYPE_BOUND_CRS)
	{
		// "Coordinates referring to a BoundCRS are expressed into its source/base CRS."
		// (https://proj.org/development/reference/cpp/crs.html)
		auto* base_crs = proj_get_source_crs(context.get(), pj);
		type = proj_get_type(base_crs);
		proj_destroy(base_crs);
	}
	
	switch (type)
	{
	case PJ_TYPE_GEOGRAPHIC_CRS:
	case PJ_TYPE_GEOGRAPHIC_2D_CRS:
	case PJ_TYPE_GEOGRAPHIC_3D_CRS:
		return true;
	default:
		return false;
	}
}

QPointF ProjTransform::forward(const LatLon& lat_lon, bool* ok) const
{
	auto const t = coordinate_epoch > 0 ? coordinate_epoch : HUGE_VAL;
	proj_errno_reset(pj);
	auto pj_coord = proj_trans(pj, PJ_FWD, proj_coord(lat_lon.longitude(), lat_lon.latitude(), 0, t));
	if (ok)
		*ok = proj_errno(pj) == 0;
	return {pj_coord.xy.x, pj_coord.xy.y};
}

LatLon ProjTransform::inverse(const QPointF& projected_coords, bool* ok) const
{
	auto const t = coordinate_epoch > 0 ? coordinate_epoch : HUGE_VAL;
	proj_errno_reset(pj);
	auto pj_coord = proj_trans(pj, PJ_INV, proj_coord(projected_coords.x(), projected_coords.y(), 0, t));
	if (ok)
		*ok = proj_errno(pj) == 0;
	return {pj_coord.lp.phi, pj_coord.lp.lam};
}

namespace {

void transformInPlace(PJ* pj, PJ_DIRECTION direction, double coordinate_epoch, double* x, double* y, std::size_t count)
{
	if (!pj)
	{
		std::fill(x, x + count, HUGE_VAL);
		std::fill(y, y + count, HUGE_VAL);
		return;
	}
	// Full-size z and t arrays: proj_trans_generic writes all components
	// back, so a broadcast (stride 0) value could leak between points.
	auto z = std::vector<double>(count, 0.0);
	auto t = std::vector<double>(count, coordinate_epoch > 0 ? coordinate_epoch : HUGE_VAL);
	auto const stride = sizeof(double);
	proj_errno_reset(pj);
	proj_trans_generic(pj, direction,
	                   x, stride, count,
	                   y, stride, count,
	                   z.data(), stride, count,
	                   t.data(), stride, count);
}

}  // namespace

void ProjTransform::forwardInPlace(double* x, double* y, std::size_t count) const
{
	transformInPlace(pj, PJ_FWD, coordinate_epoch, x, y, count);
}

void ProjTransform::inverseInPlace(double* x, double* y, std::size_t count) const
{
	transformInPlace(pj, PJ_INV, coordinate_epoch, x, y, count);
}

ProjOperationInfo ProjTransform::probeOperation(const LatLon& lat_lon) const
{
	ProjOperationInfo info;
	if (!pj)
		return info;
	
	bool ok = false;
	forward(lat_lon, &ok);
	if (!ok)
		return info;
	
	auto* ctx = context.get();
	auto const operation = ProjTransform{proj_trans_get_last_used_operation(pj), context};
	if (!operation.isValid())
		return info;
	
	info.valid = true;
	info.ballpark = proj_coordoperation_has_ballpark_transformation(ctx, operation.pj) != 0;
	info.accuracy = proj_coordoperation_get_accuracy(ctx, operation.pj);
	if (auto const* name = proj_get_name(operation.pj))
		info.name = QString::fromUtf8(name);
	return info;
}

bool ProjTransform::projectionFactors(const LatLon& lat_lon, double& convergence, double& grid_scale_factor) const
{
	if (!pj)
		return false;
	
	auto* ctx = context.get();
	auto projected = ProjTransform{};
	auto* candidate = pj;
	if (proj_get_type(candidate) == PJ_TYPE_BOUND_CRS)
	{
		// proj_factors rejects a BoundCRS (e.g. from +towgs84).
		projected = ProjTransform{proj_get_source_crs(ctx, candidate), context};
		candidate = projected.pj;
	}
	if (!candidate || proj_get_type(candidate) != PJ_TYPE_PROJECTED_CRS)
		return false;
	
	// proj_factors reports the scale in metres; Mapper's grid scale factor
	// is in CRS units (e.g. US survey feet) per metre.
	double unit_conv_factor = 0;
	{
		auto const cs = ProjTransform{proj_crs_get_coordinate_system(ctx, candidate), context};
		if (!cs.isValid()
		    || !proj_cs_get_axis_info(ctx, cs.pj, 0, nullptr, nullptr, nullptr,
		                              &unit_conv_factor, nullptr, nullptr, nullptr)
		    || !(unit_conv_factor > 0))
		{
			return false;
		}
	}
	
	// Since PROJ 9.6, proj_factors modifies the (projected CRS) object, so
	// this must not be called concurrently on the same object.
	proj_errno_reset(candidate);
	auto const factors = proj_factors(candidate, proj_coord(qDegreesToRadians(lat_lon.longitude()),
	                                                        qDegreesToRadians(lat_lon.latitude()), 0, 0));
	if (proj_errno(candidate) != 0
	    || !std::isfinite(factors.meridian_convergence)
	    || !(factors.areal_scale > 0) || !std::isfinite(factors.areal_scale))
	{
		proj_errno_reset(candidate);
		return false;
	}
	
	convergence = qRadiansToDegrees(factors.meridian_convergence);
	grid_scale_factor = std::sqrt(factors.areal_scale) / unit_conv_factor;
	return true;
}

QString ProjTransform::errorText() const
{
	auto err_no = proj_errno(pj);
	return (err_no == 0) ? QString() : QString::fromLatin1(proj_errno_string(err_no));
}




//### Georeferencing ###

const QString Georeferencing::geographic_crs_spec(QString::fromLatin1("+proj=latlong +datum=WGS84"));

const QString Georeferencing::itrf2014_frame_id(QString::fromLatin1("ITRF2014"));

Georeferencing::Georeferencing()
: state(Local),
  scale_denominator{1000},
  combined_scale_factor{1.0},
  auxiliary_scale_factor{1.0},
  grid_scale_factor{1.0},
  declination(0.0),
  grivation(0.0),
  grivation_error(0.0),
  convergence(0.0),
  map_ref_point(0, 0),
  projected_ref_point(0, 0)
{
	projSetup();
	
	updateTransformation();
	
	projected_crs_id = QString::fromLatin1("Local");
}

Georeferencing::Georeferencing(const Georeferencing& other)
: QObject(),
  state(other.state),
  scale_denominator(other.scale_denominator),
  combined_scale_factor{other.combined_scale_factor},
  auxiliary_scale_factor{other.auxiliary_scale_factor},
  grid_scale_factor(other.grid_scale_factor),
  declination(other.declination),
  grivation(other.grivation),
  grivation_error(other.grivation_error),
  convergence(other.convergence),
  map_ref_point(other.map_ref_point),
  projected_ref_point(other.projected_ref_point),
  projected_crs_id(other.projected_crs_id),
  projected_crs_spec(other.projected_crs_spec),
  projected_crs_parameters(other.projected_crs_parameters),
  enhanced_crs_spec(other.enhanced_crs_spec),
  geographic_frame(other.geographic_frame),
  coordinate_epoch(other.coordinate_epoch),
  proj_transform(makeProjTransform()),
  geographic_ref_point(other.geographic_ref_point)
{
	updateTransformation();
}

Georeferencing::~Georeferencing() = default;

Georeferencing& Georeferencing::operator=(const Georeferencing& other)
{
	if (&other == this)
		return *this;
	
	state                    = other.state;
	scale_denominator        = other.scale_denominator;
	combined_scale_factor    = other.combined_scale_factor;
	auxiliary_scale_factor   = other.auxiliary_scale_factor;
	grid_scale_factor        = other.grid_scale_factor;
	declination              = other.declination;
	grivation                = other.grivation;
	grivation_error          = other.grivation_error;
	convergence              = other.convergence;
	map_ref_point            = other.map_ref_point;
	projected_ref_point      = other.projected_ref_point;
	from_projected           = other.from_projected;
	to_projected             = other.to_projected;
	projected_crs_id         = other.projected_crs_id;
	projected_crs_spec       = other.projected_crs_spec;
	projected_crs_parameters = other.projected_crs_parameters;
	enhanced_crs_spec        = other.enhanced_crs_spec;
	geographic_frame         = other.geographic_frame;
	coordinate_epoch         = other.coordinate_epoch;
	proj_transform           = makeProjTransform();
	geographic_ref_point     = other.geographic_ref_point;
	
	emit stateChanged();
	emit transformationChanged();
	emit declinationChanged();
	emit auxiliaryScaleFactorChanged();
	emit projectionChanged();
	
	return *this;
}



bool Georeferencing::isGeographic() const
{
	return getState() == Geospatial && ProjTransform::crs(getProjectedCRSSpec()).isGeographic();
}



void Georeferencing::load(QXmlStreamReader& xml, bool load_scale_only)
{
	Q_ASSERT(xml.name() == literal::georeferencing);
	
	{
		// Reset to default values
		const QSignalBlocker block(this);
		*this = Georeferencing();
	}
	
	XmlElementReader georef_element(xml);
	std::optional<LatLon> frame_ref_point;
	scale_denominator = georef_element.attribute<int>(literal::scale);
	if (scale_denominator <= 0)
		throw FileFormatException(tr("Map scale specification invalid or missing."));
	
	if (georef_element.hasAttribute(literal::grid_scale_factor))
	{
		combined_scale_factor = roundScaleFactor(georef_element.attribute<double>(literal::grid_scale_factor));
		if (combined_scale_factor <= 0.0)
			throw FileFormatException(tr("Invalid grid scale factor: %1").arg(QString::number(combined_scale_factor)));
	}
	state = Local;
	if (load_scale_only)
	{
		xml.skipCurrentElement();
	}
	else
	{
		if (georef_element.hasAttribute(literal::auxiliary_scale_factor))
		{
			auxiliary_scale_factor = roundScaleFactor(georef_element.attribute<double>(literal::auxiliary_scale_factor));
			if (auxiliary_scale_factor <= 0.0)
				throw FileFormatException(tr("Invalid auxiliary scale factor: %1").arg(QString::number(auxiliary_scale_factor)));
		}
		grid_scale_factor = combined_scale_factor / auxiliary_scale_factor;
		
		if (georef_element.hasAttribute(literal::declination))
			declination = roundDeclination(georef_element.attribute<double>(literal::declination));
		if (georef_element.hasAttribute(literal::grivation))
		{
			grivation = roundDeclination(georef_element.attribute<double>(literal::grivation));
			grivation_error = georef_element.attribute<double>(literal::grivation) - grivation;
		}
		convergence = declination - grivation;
		
		while (xml.readNextStartElement())
		{
			if (xml.name() == literal::ref_point)
			{
				XmlElementReader ref_point_element(xml);
				map_ref_point.setX(ref_point_element.attribute<double>(literal::x));
				map_ref_point.setY(ref_point_element.attribute<double>(literal::y));
			}
			else if (xml.name() == literal::projected_crs)
			{
				XmlElementReader crs_element(xml);
				projected_crs_id = crs_element.attribute<QString>(literal::id);
				while (xml.readNextStartElement())
				{
					XmlElementReader current_element(xml);
					if (xml.name() == literal::spec)
					{
						const QString language = current_element.attribute<QString>(literal::language);
						if (language != literal::proj_4)
							throw FileFormatException(tr("Unknown CRS specification language: %1").arg(language));
						projected_crs_spec = xml.readElementText();
					}
					else if (xml.name() == literal::parameter)
					{
						projected_crs_parameters.push_back(xml.readElementText());
					}
					else if (xml.name() == literal::ref_point)
					{
						projected_ref_point.setX(current_element.attribute<double>(literal::x));
						projected_ref_point.setY(current_element.attribute<double>(literal::y));
					}
					else if (xml.name() == literal::enhanced_spec)
					{
						// Written by this version only; older versions skip it.
						// An unknown language is ignored, not an error.
						if (current_element.attribute<QString>(literal::language) == literal::proj)
							enhanced_crs_spec = xml.readElementText();
					}
					else // unknown
					{
						; // nothing
					}
				}
			}
			else if (xml.name() == literal::geographic_crs)
			{
				XmlElementReader geographic_crs_element(xml);
				if (geographic_crs_element.hasAttribute(literal::frame))
					geographic_frame = geographic_crs_element.attribute<QString>(literal::frame);
				if (geographic_crs_element.hasAttribute(literal::epoch))
					coordinate_epoch = geographic_crs_element.attribute<double>(literal::epoch);
				while (xml.readNextStartElement())
				{
					XmlElementReader current_element(xml);
					if (xml.name() == literal::spec)
					{
						const QString language = current_element.attribute<QString>(literal::language);
						if (language != literal::proj_4)
							throw FileFormatException(tr("Unknown CRS specification language: %1").arg(language));
						QString geographic_crs_spec = xml.readElementText();
						if (Georeferencing::geographic_crs_spec != geographic_crs_spec)
							throw FileFormatException(tr("Unsupported geographic CRS specification: %1").arg(geographic_crs_spec));
					}
					else if (xml.name() == literal::ref_point)
					{
						// Legacy, latitude/longitude in radiant
						double latitude  = current_element.attribute<double>(literal::lat);
						double longitude = current_element.attribute<double>(literal::lon);
						geographic_ref_point = LatLon::fromRadiant(latitude, longitude);
					}
					else if (xml.name() == literal::ref_point_deg)
					{
						// Legacy, latitude/longitude in degrees
						double latitude  = current_element.attribute<double>(literal::lat);
						double longitude = current_element.attribute<double>(literal::lon);
						geographic_ref_point = LatLon(latitude, longitude);
					}
					else if (xml.name() == literal::frame_ref_point_deg)
					{
						// Latitude/longitude in degrees, in the geographic frame
						double latitude  = current_element.attribute<double>(literal::lat);
						double longitude = current_element.attribute<double>(literal::lon);
						frame_ref_point = LatLon(latitude, longitude);
					}
					else // unknown
					{
						; // nothing
					}
				}
			}
			else // unknown
			{
				xml.skipCurrentElement();
			}
		}
	}
	
	emit stateChanged();
	updateTransformation();
	emit declinationChanged();
	if (!projected_crs_spec.isEmpty())
	{
		proj_transform = makeProjTransform();
		if (!proj_transform.isValid() && !enhanced_crs_spec.isEmpty())
		{
			// Not usable here (e.g. by another PROJ version): use the legacy spec.
			enhanced_crs_spec.clear();
			proj_transform = makeProjTransform();
		}
		// With a frame or an enhanced CRS spec, ref_point_deg holds the
		// legacy coordinates for older versions, and frame_ref_point_deg
		// the coordinates in this version's interpretation. Files written
		// before frame_ref_point_deg existed hold the frame coordinates in
		// ref_point_deg.
		if ((!geographic_frame.isEmpty() || !enhanced_crs_spec.isEmpty()) && frame_ref_point)
			geographic_ref_point = *frame_ref_point;
		state = proj_transform.isValid() ? Geospatial : BrokenGeospatial;
		updateGridCompensation();
		if (!georef_element.hasAttribute(literal::auxiliary_scale_factor))
		{
			initAuxiliaryScaleFactor();
		}
		emit auxiliaryScaleFactorChanged();
		if (proj_transform.isValid())
		{
			emit stateChanged();
		}
	}
	emit projectionChanged();
}

void Georeferencing::save(QXmlStreamWriter& xml) const
{
	XmlElementWriter georef_element(xml, literal::georeferencing);
	georef_element.writeAttribute(literal::scale, scale_denominator);
	if (combined_scale_factor != 1.0 || auxiliary_scale_factor != 1.0)
	{
		if (combined_scale_factor != 1.0)
			georef_element.writeAttribute(literal::grid_scale_factor, combined_scale_factor, scaleFactorPrecision());
		georef_element.writeAttribute(literal::auxiliary_scale_factor, auxiliary_scale_factor, scaleFactorPrecision());
	}
	if (!qIsNull(declination))
		georef_element.writeAttribute(literal::declination, declination, declinationPrecision());
	if (!qIsNull(grivation))
		georef_element.writeAttribute(literal::grivation, grivation, declinationPrecision());
		
	if (!qIsNull(map_ref_point.lengthSquared()))
	{
		XmlElementWriter ref_point_element(xml, literal::ref_point);
		ref_point_element.writeAttribute(literal::x, map_ref_point.x());
		ref_point_element.writeAttribute(literal::y, map_ref_point.y());
	}
	
	{
		XmlElementWriter crs_element(xml, literal::projected_crs);
		if (!projected_crs_id.isEmpty())
			crs_element.writeAttribute(literal::id, projected_crs_id);
		
		if (!projected_crs_spec.isEmpty())
		{
			XmlElementWriter spec_element(xml, literal::spec);
			spec_element.writeAttribute(literal::language, literal::proj_4);
			xml.writeCharacters(projected_crs_spec);
		}
		
		if (!projected_crs_parameters.empty())
		{
			for (const auto& projected_crs_parameter : projected_crs_parameters)
			{
				XmlElementWriter parameter_element(xml, literal::parameter);
				xml.writeCharacters(projected_crs_parameter);
				Q_UNUSED(parameter_element); // Suppress compiler warnings
			}
		}
		
		if (!qIsNull(projected_ref_point.manhattanLength()))
		{
			XmlElementWriter ref_point_element(xml, literal::ref_point);
			ref_point_element.writeAttribute(literal::x, projected_ref_point.x(), 6);
			ref_point_element.writeAttribute(literal::y, projected_ref_point.y(), 6);
		}
		
		// Older versions skip and drop this element, and keep using the
		// legacy spec above (cf. frameNotesRecord()).
		if (!enhanced_crs_spec.isEmpty())
		{
			XmlElementWriter spec_element(xml, literal::enhanced_spec);
			spec_element.writeAttribute(literal::language, literal::proj);
			xml.writeCharacters(enhanced_crs_spec);
		}
	}
	
	if (getState() == Geospatial)
	{
		XmlElementWriter crs_element(xml, literal::geographic_crs);
		crs_element.writeAttribute(literal::id, literal::geographic_coordinates);
		// The spec element below remains the legacy WGS84 specification so that
		// older versions can still load the file. The frame and epoch attributes
		// refine the interpretation of geographic coordinates.
		if (!geographic_frame.isEmpty())
			crs_element.writeAttribute(literal::frame, geographic_frame);
		if (coordinate_epoch > 0)
			crs_element.writeAttribute(literal::epoch, coordinate_epoch, 3);
		{
			XmlElementWriter spec_element(xml, literal::spec);
			spec_element.writeAttribute(literal::language, literal::proj_4);
			xml.writeCharacters(geographic_crs_spec);
		}
		// Older versions ignore the frame and the enhanced CRS spec, and
		// interpret ref_point_deg as WGS84 ensemble coordinates under the
		// legacy spec. Give them the coordinates which they would compute
		// themselves from the projected reference point, so that the
		// georeferencing they see is consistent. This version's coordinates
		// follow in frame_ref_point_deg, which older versions skip.
		auto const enhanced = !geographic_frame.isEmpty() || !enhanced_crs_spec.isEmpty();
		auto legacy_ref_point = geographic_ref_point;
		if (enhanced)
		{
			auto const legacy_transform = ProjTransform{projected_crs_spec};
			bool ok = false;
			auto const legacy = legacy_transform.isValid() ? legacy_transform.inverse(projected_ref_point, &ok) : LatLon{};
			if (ok)
				legacy_ref_point = legacy;
		}
		if (XMLFileFormat::active_version < 6)
		{
			// Legacy compatibility
			XmlElementWriter ref_point_element(xml, literal::ref_point);
			ref_point_element.writeAttribute(literal::lat, degToRad(legacy_ref_point.latitude()), 10);
			ref_point_element.writeAttribute(literal::lon, degToRad(legacy_ref_point.longitude()), 10);
		}
		{
			XmlElementWriter ref_point_element(xml, literal::ref_point_deg);
			ref_point_element.writeAttribute(literal::lat, legacy_ref_point.latitude(), 8);
			ref_point_element.writeAttribute(literal::lon, legacy_ref_point.longitude(), 8);
		}
		if (enhanced)
		{
			XmlElementWriter ref_point_element(xml, literal::frame_ref_point_deg);
			ref_point_element.writeAttribute(literal::lat, geographic_ref_point.latitude(), 8);
			ref_point_element.writeAttribute(literal::lon, geographic_ref_point.longitude(), 8);
		}
	}
}


void Georeferencing::setState(Georeferencing::State const value)
{
	if (getState() != value)
	{
		state = value;
		updateTransformation();
		
		if (value == Local)
		{
			setProjectedCRS(QStringLiteral("Local"), {});
		}
		
		emit stateChanged();
	}
}

void Georeferencing::setScaleDenominator(int value)
{
	Q_ASSERT(value > 0);
	if (scale_denominator != (unsigned int)value)
	{
		scale_denominator = value;
		updateTransformation();
	}
}

void Georeferencing::setCombinedScaleFactor(double value)
{
	Q_ASSERT(value > 0);
	double combined_scale_factor = roundScaleFactor(value);
	double auxiliary_scale_factor = roundScaleFactor(value / grid_scale_factor);
	setScaleFactors(combined_scale_factor, auxiliary_scale_factor);
}

void Georeferencing::setAuxiliaryScaleFactor(double value)
{
	Q_ASSERT(value > 0);
	double auxiliary_scale_factor = roundScaleFactor(value);
	double combined_scale_factor = roundScaleFactor(value * grid_scale_factor);
	setScaleFactors(combined_scale_factor, auxiliary_scale_factor);
}

void Georeferencing::setScaleFactors(double combined_scale_factor, double auxiliary_scale_factor)
{
	bool combined_change = combined_scale_factor != this->combined_scale_factor;
	bool auxiliary_change = auxiliary_scale_factor != this->auxiliary_scale_factor;
	if (combined_change || auxiliary_change)
	{
		this->auxiliary_scale_factor = auxiliary_scale_factor;
		this->combined_scale_factor = combined_scale_factor;
		if (combined_change)
			updateTransformation();
		if (auxiliary_change)
			emit auxiliaryScaleFactorChanged();
	}
}

void Georeferencing::setDeclination(double value)
{
	double declination = roundDeclination(value);
	double grivation = roundDeclination(value - convergence);
	setDeclinationAndGrivation(declination, grivation);
}

void Georeferencing::setGrivation(double value)
{
	double grivation = roundDeclination(value);
	double declination = roundDeclination(value + convergence);
	setDeclinationAndGrivation(declination, grivation);
}

void Georeferencing::setDeclinationAndGrivation(double declination, double grivation)
{
	bool declination_change = declination != this->declination;
	bool grivation_change = grivation != this->grivation;
	if (declination_change || grivation_change)
	{
		this->declination = declination;
		this->grivation   = grivation;
		this->grivation_error = 0.0;
		if (grivation_change)
			updateTransformation();
		
		if (declination_change)
			emit declinationChanged();
	}
}

void Georeferencing::setMapRefPoint(const MapCoord& point)
{
	if (map_ref_point != point)
	{
		map_ref_point = point;
		updateTransformation();
	}
}

void Georeferencing::setProjectedRefPoint(const QPointF& point, bool update_grivation, bool update_scale_factor)
{
	if (projected_ref_point != point || getState() == Geospatial)
	{
		projected_ref_point = point;
		bool ok = {};
		LatLon new_geo_ref_point;
		
		switch (getState())
		{
		case Local:
		case BrokenGeospatial:
			break;
		case Geospatial:
			new_geo_ref_point = toGeographicCoords(point, &ok);
			if (ok && new_geo_ref_point != geographic_ref_point)
			{
				geographic_ref_point = new_geo_ref_point;
				updateGridCompensation();
				if (update_grivation)
					updateGrivation();
				if (update_scale_factor)
					updateCombinedScaleFactor();
				emit projectionChanged();
			}
		}
		updateTransformation();
	}
}

QString Georeferencing::getProjectedCRSName() const
{
	QString name = tr("Local");
	if (auto temp = CRSTemplateRegistry().find(projected_crs_id))
		name = temp->name();
	
	return name;
}

QString Georeferencing::getProjectedCoordinatesName() const
{
	QString name = tr("Local coordinates");
	if (auto temp = CRSTemplateRegistry().find(projected_crs_id))
		name = temp->coordinatesName(projected_crs_parameters);
	
	return name;
}

double Georeferencing::getConvergence() const
{
	return convergence;
}

void Georeferencing::updateGridCompensation()
{
	convergence = 0.0;
	grid_scale_factor = 1.0;

	if (getState() != Geospatial)
		return;

	// The analytical (or PROJ-internal numeric) factors of the map projection.
	{
		double factor_convergence = 0;
		double factor_scale = 0;
		auto const crs = ProjTransform::crs(getEffectiveCRSSpec());
		if (crs.projectionFactors(geographic_ref_point, factor_convergence, factor_scale))
		{
			convergence = factor_convergence;
			grid_scale_factor = factor_scale;
			return;
		}
	}

	// Fallback for geographic CRSs and errors: finite differences.
	const double delta = 1000.0; // meters

	QString local_crs_spec = QString::fromLatin1("+proj=sterea +lat_0=%1 +lon_0=%2 +ellps=WGS84 +units=m")
	        .arg(geographic_ref_point.latitude(), 0, 'f')
	        .arg(geographic_ref_point.longitude(), 0, 'f');
	ProjTransform local_proj_transform(local_crs_spec);
	if (!local_proj_transform.isValid())
		return;

	// Determine 1 km baselines west-east and south-north on the ellipsoid.
	bool ok_east_point = false;
	const QPointF east_projected_coords {delta/2, 0};
	const LatLon east_point = local_proj_transform.inverse(east_projected_coords, &ok_east_point);

	bool ok_north_point = false;
	const QPointF north_projected_coords {0, delta/2};
	const LatLon north_point = local_proj_transform.inverse(north_projected_coords, &ok_north_point);

	bool ok_west_point = false;
	const QPointF west_projected_coords {-delta/2, 0};
	const LatLon west_point = local_proj_transform.inverse(west_projected_coords, &ok_west_point);

	bool ok_south_point = false;
	const QPointF south_projected_coords {0, -delta/2};
	const LatLon south_point = local_proj_transform.inverse(south_projected_coords, &ok_south_point);

	if (!(ok_east_point && ok_north_point && ok_west_point && ok_south_point))
		return;

	// Get projected coordinates on same meridian and on same parallel around reference point.
	bool ok_east = false;
	QPointF projected_east  = toProjectedCoords(east_point,  &ok_east);
	bool ok_north = false;
	QPointF projected_north = toProjectedCoords(north_point, &ok_north);
	bool ok_west = false;
	QPointF projected_west  = toProjectedCoords(west_point,  &ok_west);
	bool ok_south = false;
	QPointF projected_south = toProjectedCoords(south_point, &ok_south);
	if (!(ok_east && ok_north && ok_west && ok_south))
		return;

	// Points on the same meridian
	const double d_northing_dy = (projected_north.y() - projected_south.y()) / delta;
	const double d_easting_dy = (projected_north.x() - projected_south.x()) / delta;
	// Points on the same parallel
	const double d_northing_dx = (projected_east.y() - projected_west.y()) / delta;
	const double d_easting_dx = (projected_east.x() - projected_west.x()) / delta;

	// A transform with a tiny (or negative) determinant is nonsense for a map, and
	// would cause blow-ups.
	const double determinant = d_easting_dx*d_northing_dy - d_northing_dx*d_easting_dy;
	if (determinant < 0.00000000001)
		return;

	convergence = qRadiansToDegrees(atan2(d_northing_dx - d_easting_dy,
	                                      d_easting_dx + d_northing_dy));
	grid_scale_factor = sqrt(determinant);
}

void Georeferencing::setGeographicRefPoint(LatLon lat_lon, bool update_grivation, bool update_scale_factor)
{
	bool geo_ref_point_changed = geographic_ref_point != lat_lon;
	if (geo_ref_point_changed || getState() == Geospatial)
	{
		geographic_ref_point = lat_lon;
		if (getState() == Local)
			setState(BrokenGeospatial);
		
		bool ok = {};
		QPointF new_projected_ref = toProjectedCoords(lat_lon, &ok);
		if (ok && new_projected_ref != projected_ref_point)
		{
			projected_ref_point = new_projected_ref;
			updateGridCompensation();
			if (update_grivation)
				updateGrivation();
			if (update_scale_factor)
				updateCombinedScaleFactor();
			updateTransformation();
			emit projectionChanged();
		}
		else if (geo_ref_point_changed)
		{
			emit projectionChanged();
		}
	}
}

void Georeferencing::updateTransformation()
{
	// Use the grivation and combined scale factor.
	QTransform transform;
	transform.translate(projected_ref_point.x(), projected_ref_point.y());
	transform.rotate(-grivation);
	double scale = combined_scale_factor * scale_denominator / 1000.0; // to meters
	transform.scale(scale, -scale);
	transform.translate(-map_ref_point.x(), -map_ref_point.y());
	
	if (to_projected != transform)
	{
		to_projected   = transform;
		from_projected = transform.inverted();
		emit transformationChanged();
	}
}

void Georeferencing::updateCombinedScaleFactor()
{
	setAuxiliaryScaleFactor(auxiliary_scale_factor);
}

void Georeferencing::initAuxiliaryScaleFactor()
{
	setCombinedScaleFactor(combined_scale_factor);
}

void Georeferencing::updateGrivation()
{
	setDeclination(declination);
}

void Georeferencing::initDeclination()
{
	setGrivation(grivation);
}

void Georeferencing::setTransformationDirectly(const QTransform& transform)
{
	if (transform != to_projected)
	{
		to_projected = transform;
		from_projected = to_projected.inverted();
		emit transformationChanged();
	}
}

const QTransform& Georeferencing::mapToProjected() const
{
	return to_projected;
}

const QTransform& Georeferencing::projectedToMap() const
{
	return from_projected;
}



ProjTransform Georeferencing::makeProjTransform() const
{
	return makeProjTransform(getEffectiveCRSSpec(), geographic_frame, coordinate_epoch);
}

QString Georeferencing::getEffectiveCRSSpec() const
{
	return enhanced_crs_spec.isEmpty() ? projected_crs_spec : enhanced_crs_spec;
}

// static
QString Georeferencing::epsgSpecForInitSpec(const QString& spec)
{
	static const QRegularExpression init_epsg(QStringLiteral("^\\s*\\+init=epsg:(\\d+)\\s*$"));
	auto const match = init_epsg.match(spec);
	if (!match.hasMatch())
		return {};
	return QLatin1String("EPSG:") + match.captured(1);
}

// static
ProjTransform Georeferencing::makeProjTransform(const QString& projected_crs_spec, const QString& geographic_frame, double coordinate_epoch)
{
	if (geographic_frame.isEmpty())
		return ProjTransform{projected_crs_spec};

	auto spec = projected_crs_spec;
	{
		// With PROJ.4 init rules, "+init=epsg:..." resolves to a CRS bound to
		// WGS84, typically via a low-accuracy (often null) datum shift which
		// would short-circuit the accurate transformation from the geographic
		// frame. Use the authority code directly instead.
		auto const epsg_spec = epsgSpecForInitSpec(spec);
		if (!epsg_spec.isEmpty())
			spec = epsg_spec;
	}
	return {spec, geographicCrsSpecForFrame(geographic_frame), coordinate_epoch};
}

void Georeferencing::setGeographicFrame(const QString& frame_id, double epoch)
{
	if (geographic_frame == frame_id && coordinate_epoch == epoch)
		return;

	geographic_frame = frame_id;
	coordinate_epoch = epoch;
	if (!projected_crs_spec.isEmpty())
	{
		proj_transform = makeProjTransform();
		setState(proj_transform.isValid() ? Geospatial : BrokenGeospatial);
		if (getState() == Geospatial)
			updateGridCompensation();
	}
	emit projectionChanged();
}

bool Georeferencing::isCoordinateEpochUnknown() const
{
	// Never in the legacy WGS84 ensemble mode.
	if (geographic_frame.isEmpty() || coordinate_epoch > 0 || getState() != Geospatial)
		return false;

#if PROJ_VERSION_MAJOR > 9 || (PROJ_VERSION_MAJOR == 9 && PROJ_VERSION_MINOR >= 9)
	return ProjTransform::crs(geographicCrsSpecForFrame(geographic_frame)).isDynamicCrs()
	       || ProjTransform::crs(projected_crs_spec).isDynamicCrs();
#else
	// The only supported geographic frame, ITRF2014, is dynamic.
	return true;
#endif
}

QString Georeferencing::coordinateEpochNote() const
{
	if (!isCoordinateEpochUnknown())
		return {};
	return tr("Note: The coordinate epoch of %1 is unknown. Positions are transformed at the reference epoch "
	          "of the transformation, which may differ by decimeters from the actual epoch. "
	          "Set the epoch to remove this note.")
	       .arg(geographic_frame);
}

namespace {

/// The start of the notes line which records the geographic frame and the
/// enhanced CRS spec. It must stay stable: files carry it through older
/// versions of Mapper, and earlier builds of this version look for it.
const QLatin1String frame_notes_prefix("Mapper georeferencing data (keeps the reference frame for newer Mapper versions, please do not edit): ");

/**
 * Escapes a value for the notes record.
 * 
 * The result is printable ASCII on a single line: older versions show the
 * notes in a plain text editor whose toPlainText() normalizes some
 * characters (e.g. no-break spaces), and the record separates its fields
 * by ';'. All other bytes of the UTF-8 encoding, '%' and ';' are
 * percent-encoded.
 */
QString escapeRecordValue(const QString& value)
{
	QString result;
	auto const utf8 = value.toUtf8();
	result.reserve(utf8.size());
	for (auto const byte : utf8)
	{
		auto const c = static_cast<unsigned char>(byte);
		if (c >= 0x20 && c < 0x7f && c != '%' && c != ';')
			result.append(QLatin1Char(char(c)));
		else
			result.append(QString::asprintf("%%%02X", unsigned(c)));
	}
	return result;
}

QString unescapeRecordValue(QStringView value)
{
	return QString::fromUtf8(QByteArray::fromPercentEncoding(value.toLatin1()));
}

/// The tolerance for the projected reference point in the notes record,
/// which is recorded with 3 decimals.
constexpr auto record_projected_tolerance = 0.001;  // projected CRS units, i.e. meters

/// The tolerance for the recorded geographic reference point: the legacy
/// and the frame interpretations differ by decimeters to meters for the
/// datums where the frame matters (cf. GeoreferencingTest).
constexpr auto record_geographic_tolerance = 0.05;  // projected CRS units, i.e. meters

}  // namespace

// static
QString Georeferencing::legacyCRSFingerprint(const QString& spec)
{
	return QString::fromLatin1(QCryptographicHash::hash(spec.toUtf8(), QCryptographicHash::Sha1).toHex().left(8));
}

QString Georeferencing::frameNotesRecord() const
{
	if ((geographic_frame.isEmpty() && enhanced_crs_spec.isEmpty()) || getState() != Geospatial)
		return {};
	
	auto const c_locale = QLocale::c();
	auto record = QString(frame_notes_prefix);
	if (!geographic_frame.isEmpty())
	{
		record += QLatin1String("frame=") + geographic_frame
		          + QLatin1String("; epoch=") + c_locale.toString(coordinate_epoch, 'f', 3)
		          + QLatin1String("; ");
	}
	record += QLatin1String("lat=") + c_locale.toString(geographic_ref_point.latitude(), 'f', 8)
	          + QLatin1String("; lon=") + c_locale.toString(geographic_ref_point.longitude(), 'f', 8);
	if (!enhanced_crs_spec.isEmpty())
	{
		// The fingerprint of the legacy spec and the projected reference
		// point tell whether an older version changed the georeferencing.
		record += QLatin1String("; crs=") + escapeRecordValue(enhanced_crs_spec)
		          + QLatin1String("; legacy=") + legacyCRSFingerprint(projected_crs_spec)
		          + QLatin1String("; x=") + c_locale.toString(projected_ref_point.x(), 'f', 3)
		          + QLatin1String("; y=") + c_locale.toString(projected_ref_point.y(), 'f', 3);
	}
	return record;
}

std::optional<Georeferencing::FrameNotesRecord> Georeferencing::takeFrameNotesRecord(QString& notes)
{
	auto const start = notes.indexOf(frame_notes_prefix);
	if (start < 0 || (start > 0 && notes.at(start - 1) != QLatin1Char('\n')))
		return std::nullopt;
	
	auto end = notes.indexOf(QLatin1Char('\n'), start);
	if (end < 0)
		end = notes.size();
	auto const line = QStringView{notes}.mid(start + frame_notes_prefix.size(), end - start - frame_notes_prefix.size()).trimmed();
	
	FrameNotesRecord record;
	bool has_lat = false;
	bool has_lon = false;
	bool has_x = false;
	bool has_y = false;
	auto const c_locale = QLocale::c();
	for (auto const item : line.split(QLatin1Char(';')))
	{
		auto const separator = item.indexOf(QLatin1Char('='));
		if (separator < 0)
			continue;
		auto const key = item.left(separator).trimmed();
		auto const value = item.mid(separator + 1).trimmed();
		bool ok = false;
		if (key == QLatin1String("frame"))
		{
			record.frame = value.toString();
		}
		else if (key == QLatin1String("epoch"))
		{
			record.epoch = c_locale.toDouble(value, &ok);
			if (!ok)
				record.epoch = 0;
		}
		else if (key == QLatin1String("lat"))
		{
			auto const lat = c_locale.toDouble(value, &has_lat);
			record.ref_point = LatLon(lat, record.ref_point.longitude());
		}
		else if (key == QLatin1String("lon"))
		{
			auto const lon = c_locale.toDouble(value, &has_lon);
			record.ref_point = LatLon(record.ref_point.latitude(), lon);
		}
		else if (key == QLatin1String("crs"))
		{
			record.crs = unescapeRecordValue(value);
		}
		else if (key == QLatin1String("legacy"))
		{
			record.legacy_fingerprint = value.toString();
		}
		else if (key == QLatin1String("x"))
		{
			record.projected_ref_point.setX(c_locale.toDouble(value, &has_x));
		}
		else if (key == QLatin1String("y"))
		{
			record.projected_ref_point.setY(c_locale.toDouble(value, &has_y));
		}
	}
	
	// Remove the line, and the blank line which separated it from the
	// user's notes when it was appended (cf. XMLFileExporter).
	auto remove_start = start;
	auto remove_end = end < notes.size() ? end + 1 : end;
	if (remove_end == notes.size() && remove_start >= 2
	    && notes.at(remove_start - 1) == QLatin1Char('\n')
	    && notes.at(remove_start - 2) == QLatin1Char('\n'))
	{
		remove_start -= 2;
	}
	notes.remove(remove_start, remove_end - remove_start);
	
	// An enhanced CRS spec is valid only with its fingerprint.
	if (record.legacy_fingerprint.isEmpty() || !has_x || !has_y)
		record.crs.clear();
	if ((record.frame.isEmpty() && record.crs.isEmpty()) || !has_lat || !has_lon)
		return std::nullopt;
	return record;
}

bool Georeferencing::restoreFromNotesRecord(const FrameNotesRecord& record)
{
	if (getState() != Geospatial)
		return false;
	if (!record.frame.isEmpty() && record.frame != itrf2014_frame_id)
		return false;
	if (record.frame.isEmpty() && record.crs.isEmpty())
		return false;
	
	auto candidate = Georeferencing{*this};
	if (!record.crs.isEmpty())
	{
		// The older version must have kept the legacy spec and the
		// reference point which this version recorded.
		if (record.legacy_fingerprint != legacyCRSFingerprint(projected_crs_spec))
			return false;
		auto const delta = record.projected_ref_point - projected_ref_point;
		if (std::hypot(delta.x(), delta.y()) > record_projected_tolerance)
			return false;
		if (!candidate.applyEnhancedCRSSpec(record.crs))
			return false;
	}
	if (!record.frame.isEmpty())
	{
		candidate.setGeographicFrame(record.frame, record.epoch);
		if (candidate.getState() != Geospatial)
			return false;
	}
	
	// Within this tolerance, the record's reference point still describes
	// this georeferencing.
	bool ok = false;
	auto const projected = candidate.proj_transform.forward(record.ref_point, &ok);
	auto const consistent = ok && std::hypot(projected.x() - projected_ref_point.x(), projected.y() - projected_ref_point.y()) <= record_geographic_tolerance;
	auto ref_point = record.ref_point;
	if (!consistent)
	{
		// The frame is verified only by its reference point.
		if (!record.frame.isEmpty())
			return false;
		// The enhanced CRS spec is verified by its fingerprint. Determine
		// the reference point (e.g. after a change of the PROJ version).
		ref_point = candidate.proj_transform.inverse(projected_ref_point, &ok);
		if (!ok)
			return false;
	}
	
	*this = candidate;
	geographic_ref_point = ref_point;
	return true;
}


bool Georeferencing::applyEnhancedCRSSpec(const QString& spec)
{
	auto const previous = enhanced_crs_spec;
	enhanced_crs_spec = spec;
	if (!spec.isEmpty())
	{
		if (escapeRecordValue(spec).size() > maxEnhancedCRSSpecLength() || projected_crs_spec.isEmpty())
		{
			enhanced_crs_spec.clear();
		}
		else
		{
			auto transform = makeProjTransform();
			if (transform.isValid())
			{
				proj_transform = std::move(transform);
				setState(Geospatial);
				if (enhanced_crs_spec != previous)
				{
					updateGridCompensation();
					emit projectionChanged();
				}
				return true;
			}
			enhanced_crs_spec.clear();
		}
	}
	if (enhanced_crs_spec != previous && !projected_crs_spec.isEmpty())
	{
		proj_transform = makeProjTransform();
		setState(proj_transform.isValid() ? Geospatial : BrokenGeospatial);
		if (getState() == Geospatial)
			updateGridCompensation();
		emit projectionChanged();
	}
	return spec.isEmpty();
}


bool Georeferencing::setProjectedCRS(const QString& id, QString spec, std::vector<QString> params)
{
	return setProjectedCRS(id, std::move(spec), std::move(params), {});
}

bool Georeferencing::setProjectedCRS(const QString& id, QString spec, std::vector<QString> params, QString enhanced_spec)
{
	// Default return value if no change is necessary
	bool ok = (getState() == Geospatial || projected_crs_spec.isEmpty());
	
	for (const auto& substitution : spec_substitutions)
	{
		if (QLatin1String(substitution[0]) == spec)
		{
			spec = QString::fromLatin1(substitution[1]);
			// The substitute deliberately differs from the authority's
			// definition. Don't let the enhanced spec bypass it.
			enhanced_spec.clear();
			break;
		}
	}
	if (spec.isEmpty())
		enhanced_spec.clear();
	
	// Changes in params shall already be recorded in spec
	if (projected_crs_id != id
	    || projected_crs_spec != spec
	    || projected_crs_parameters.size() != params.size()
	    || !std::equal(begin(params), end(params), begin(projected_crs_parameters))
	    || enhanced_crs_spec != enhanced_spec
	    || (!ok && !spec.isEmpty()) )
	{
		projected_crs_id = id;
		projected_crs_spec = spec;
		enhanced_crs_spec.clear();
		if (projected_crs_spec.isEmpty())
		{
			projected_crs_parameters.clear();
			proj_transform = {};
			ok = (getState() == Local);
			if (!ok)
				setState(BrokenGeospatial);
		}
		else
		{
			projected_crs_parameters.swap(params); // params was passed by value!
			proj_transform = makeProjTransform();
			ok = proj_transform.isValid();
			if (ok)
				setState(Geospatial);
			else
				setState(BrokenGeospatial);
			// The enhanced spec is optional: without it, the legacy spec
			// remains in effect.
			if (ok && !enhanced_spec.isEmpty())
			{
				QSignalBlocker block(this);
				applyEnhancedCRSSpec(enhanced_spec);
			}
		}
		if (getState() == Geospatial)
			updateGridCompensation();
		
		emit projectionChanged();
	}
	
	return ok;
}


QPointF Georeferencing::toProjectedCoords(const MapCoord& map_coords) const
{
	return to_projected.map(QPointF(map_coords));
}

QPointF Georeferencing::toProjectedCoords(const MapCoordF& map_coords) const
{
	return to_projected.map(map_coords);
}

MapCoord Georeferencing::toMapCoords(const QPointF& projected_coords) const
{
	return MapCoord(from_projected.map(projected_coords));
}

MapCoordF Georeferencing::toMapCoordF(const QPointF& projected_coords) const
{
	return MapCoordF(from_projected.map(projected_coords));
}

LatLon Georeferencing::toGeographicCoords(const MapCoordF& map_coords, bool* ok) const
{
	return toGeographicCoords(toProjectedCoords(map_coords), ok);
}

LatLon Georeferencing::toGeographicCoords(const QPointF& projected_coords, bool* ok) const
{
	return proj_transform.isValid() ? proj_transform.inverse(projected_coords, ok) : LatLon{};
}

QPointF Georeferencing::toProjectedCoords(const LatLon& lat_lon, bool* ok) const
{
	return proj_transform.isValid() ? proj_transform.forward(lat_lon, ok) : QPointF{};
}

MapCoord Georeferencing::toMapCoords(const LatLon& lat_lon, bool* ok) const
{
	return toMapCoords(toProjectedCoords(lat_lon, ok));
}

MapCoordF Georeferencing::toMapCoordF(const LatLon& lat_lon, bool* ok) const
{
	return toMapCoordF(toProjectedCoords(lat_lon, ok));
}

MapCoordF Georeferencing::toMapCoordF(const Georeferencing* other, const MapCoordF& map_coords, bool* ok) const
{
	if (!other)
	{
		if (ok)
			*ok = true;
		return map_coords;
	}
	
	if (getState() != Geospatial || other->getState() != Geospatial)
	{
		if (ok)
			*ok = getState() != BrokenGeospatial && other->getState() != BrokenGeospatial;
		return toMapCoordF(other->toProjectedCoords(map_coords));
	}
	
	if (enhanced_crs_spec != other->enhanced_crs_spec
	    && projected_crs_spec == other->projected_crs_spec
	    && geographic_frame == other->geographic_frame
	    && coordinate_epoch == other->coordinate_epoch)
	{
		// The same (legacy) CRS, but only one side has the enhanced spec,
		// e.g. a template which took the map's legacy spec. Their projected
		// coordinates agree, as in older versions; going through geographic
		// coordinates with two different operations would not.
		if (ok)
			*ok = true;
		return toMapCoordF(other->toProjectedCoords(map_coords));
	}

	bool ok_forward = proj_transform.isValid();
	bool ok_inverse = other->proj_transform.isValid();
	QPointF projected = other->toProjectedCoords(map_coords);
	if (ok_forward && ok_inverse) {
		// Use geographic coordinates as intermediate step to enforce
		// that coordinates are assumed to have WGS84 datum if datum is specified in only one CRS spec.
		/// \todo Use direct pipeline instead of intermediate WGS84
		bool ok_inverse, ok_forward;
		projected = proj_transform.forward(other->proj_transform.inverse(projected, &ok_inverse), &ok_forward);
	}
	if (ok)
		*ok = ok_inverse && ok_forward;
	return toMapCoordF(projected);
}

QString Georeferencing::getErrorText() const
{
	return proj_transform.errorText();
}

ProjOperationInfo Georeferencing::getGeographicOperation() const
{
	if (getState() != Geospatial)
		return {};
	return proj_transform.probeOperation(geographic_ref_point);
}

double Georeferencing::radToDeg(double val)
{
	return qRadiansToDegrees(val);
}

double Georeferencing::degToRad(double val)
{
	return qDegreesToRadians(val);
}

QString Georeferencing::degToDMS(double val)
{
	qint64 tmp = qAbs(val) * 360000;
	int csec = tmp % 6000;
	tmp = tmp / 6000;
	int min = tmp % 60;
	int deg = tmp / 60;
	QString ret = QString::fromUtf8("%1°%2'%3\"").arg(val < 0 ? -deg : deg).arg(min).arg(QLocale().toString(csec/100.0,'f',2));
	return ret;
}

QDebug operator<<(QDebug dbg, const Georeferencing &georef)
{
	auto state = [](auto state) -> const char* {
		switch (state)
		{
		case Georeferencing::Local:
			return "local";
		case Georeferencing::BrokenGeospatial:
			return "broken";
		case Georeferencing::Geospatial:
			return "geospatial";
		}
		return "unknown";
	};
	dbg.nospace() 
	  << "Georeferencing(1:" << georef.scale_denominator
	  << " " << georef.combined_scale_factor
	  << " " << georef.declination
	  << " " << georef.grivation
	  << "deg, " << georef.projected_crs_id
	  << " (" << georef.projected_crs_spec
	  << ") " << QString::number(georef.projected_ref_point.x(), 'f', 8) << "," << QString::number(georef.projected_ref_point.y(), 'f', 8)
	  << ", " << state(georef.getState())
	  << ")";
	return dbg.space();
}


}  // namespace OpenOrienteering
