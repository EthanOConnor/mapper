#
#    Copyright 2012-2022, 2025, 2026 Kai Pastor
#    
#    This file is part of OpenOrienteering.
# 
#    OpenOrienteering is free software: you can redistribute it and/or modify
#    it under the terms of the GNU General Public License as published by
#    the Free Software Foundation, either version 3 of the License, or
#    (at your option) any later version.
# 
#    OpenOrienteering is distributed in the hope that it will be useful,
#    but WITHOUT ANY WARRANTY; without even the implied warranty of
#    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
#    GNU General Public License for more details.
# 
#    You should have received a copy of the GNU General Public License
#    along with OpenOrienteering.  If not, see <http://www.gnu.org/licenses/>.


set(CMAKE_AUTOMOC ON)

configure_file(test_config.h.in ${CMAKE_CURRENT_BINARY_DIR}/test_config.h @ONLY)


# This function defines a test from a list of source file names
# (without ending). For each filename, a .cpp file and .h must exist.
# The .h file is processed with Qt's moc.
# The first filename is also used as the name of the executable file and
# as the name of the test.
#
# The test executable is linked only to external libraries by default.
# It only needs to be rebuild and run when one of its components was modified.
# Additional link libraries may be added to the executable target as usual.
#
# Tests are registered directly with CTest. IDEs and CI use the same entrypoint.
function(add_test_helper testname)
	unset(TEST_${testname}_SRCS)
	set(manual_test 0)
	foreach(arg ${ARGN})
		if("${arg}" STREQUAL "MANUAL")
			set(manual_test 1)
		else()
			list(APPEND TEST_${testname}_SRCS ${arg}.cpp)
		endif()
	endforeach()
	add_executable(${testname} ${testname}.cpp ${TEST_${testname}_SRCS})
	mapper_target_defaults(${testname})
	target_compile_definitions(${testname} PRIVATE
	  QT_NO_CAST_FROM_ASCII
	  QT_NO_CAST_TO_ASCII
	  QTEST_THROW_ON_FAIL
	  QTEST_THROW_ON_SKIP
	  QT_USE_QSTRINGBUILDER
	)
	target_include_directories(${testname} PRIVATE
	  "${PROJECT_BINARY_DIR}/src"
	  "${PROJECT_SOURCE_DIR}/src"
	  "${CMAKE_CURRENT_BINARY_DIR}"
	)
	target_link_libraries(${testname} PRIVATE
	  # PROJ::proj, not ${PROJ_LIBRARIES}: see src/CMakeLists.txt.
	  PROJ::proj
	  Qt6::Test
	  Qt6::Gui
	  Clipper2::Clipper2
	)
	if("${ARGN}" MATCHES "crs_template_implementation")
		target_link_libraries(${testname} PRIVATE Qt6::Widgets)
	endif()
	if(NOT manual_test)
		if(WIN32)
			# Preserve diagnostics even when the hosted runner cannot attach the
			# GUI-linked executable's standard streams to CTest.
			add_test(NAME ${testname} COMMAND $<TARGET_FILE:${testname}>
			  -o "${CMAKE_CURRENT_BINARY_DIR}/${testname}.txt,txt"
			)
		else()
			add_test(NAME ${testname} COMMAND $<TARGET_FILE:${testname}> -o -,txt)
		endif()
		set_tests_properties(${testname} PROPERTIES
		  WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
		)
		if(Mapper_USE_GDAL)
			# Only development builds search the build tree for "data:", so
			# point GDAL at the staged data directly. Otherwise a static GDAL
			# uses its build-time data path, gone once vcpkg cleans packages.
			set_property(TEST ${testname} APPEND PROPERTY ENVIRONMENT
			  "GDAL_DATA=${PROJECT_BINARY_DIR}/gdal"
			)
		endif()
		if(WIN32)
			# Qt GUI executables do not inherit the hosted runner's console by
			# default. Attach it so a failing Qt Test reports its assertion.
			set_property(TEST ${testname} APPEND PROPERTY ENVIRONMENT
			  "QT_WIN_DEBUG_CONSOLE=attach"
			)
		endif()
	endif()
endfunction()


# This function defines a unit test from a list of source file names
# (without ending). For each filename, a .cpp file and .h must exist.
# The .h file is processed with Qt's moc.
# The first filename is also used as the name of the executable file and
# as the name of the test.
#
# When Mapper_DEVELOPMENT_BUILD is enabled, a unit test executable is linked
# only to external libraries by default. It only needs to be rebuild and run
# when its explicit sources are modified.
# 
# When Mapper_DEVELOPMENT_BUILD is disabled, the additional explicit sources
# are ignored, and the unit test executable is linked directly to the
# Mapper_Common library. This is a faster choice for one-time builds like CI,
# and it also avoids problems with collecting test coverage information.
#
function(add_unit_test testname)
	if(Mapper_DEVELOPMENT_BUILD)
		add_test_helper("${testname}" ${ARGN})
	elseif("${ARGN}" MATCHES "MANUAL")
		add_system_test("${testname}" MANUAL)
	else()
		add_system_test("${testname}")
	endif()
endfunction()


# This function defines a system test from a list of source file names
# (without ending). For each filename, a .cpp file and .h must exist.
# The .h file is processed with Qt's moc.
# The first filename is also used as the name of the executable file and
# as the name of the test.
#
# A system test executable is linked to the full Mapper runtime.
# That is why it will be rebuild and run very often.
#
function(add_system_test testname)
	add_test_helper("${testname}" ${ARGN})
	target_link_libraries(${testname} PRIVATE
	  Mapper_Common
	  Qt6::Widgets
	)
endfunction()


add_library(MapperTestUtils STATIC
    image-difference.cpp
)
target_link_libraries(MapperTestUtils PRIVATE
  Qt6::Widgets
  Qt6::Test
)


# Unit tests
add_unit_test(tst_qglobal)
add_unit_test(autosave_t MANUAL ../src/core/autosave
	../src/core/document_path
	../src/settings
	../src/util/translation_util
)
add_unit_test(document_path_t ../src/core/document_path)
add_unit_test(encoding_t ../src/util/encoding)
target_link_libraries(encoding_t PRIVATE ICU::uc)
add_unit_test(georef_ocd_mapping_t
	../src/settings
	../src/util/translation_util
	../src/gui/util_gui
	../src/gui/widgets/crs_param_widgets
	../src/core/georeferencing
	../src/core/crs_template
	../src/core/crs_template_implementation
	../src/fileformats/ocd_georef_fields
	../src/fileformats/file_format
	../src/util/key_value_container
	../src/util/encoding
	../src/util/xml_stream_util
	../src/core/map_coord
)
add_unit_test(georeferencing_t ../src/core/georeferencing
	../src/settings
	../src/util/translation_util
	../src/core/crs_template
	../src/core/crs_template_implementation
	../src/core/latlon
	../src/gui/util_gui
	../src/gui/widgets/crs_param_widgets
	../src/mapper_resource
	../src/fileformats/file_format
	../src/util/key_value_container
	../src/util/encoding
	../src/util/xml_stream_util
	../src/core/map_coord
)
target_link_libraries(georef_ocd_mapping_t PRIVATE ICU::uc)
target_link_libraries(georeferencing_t PRIVATE ICU::uc)
if (Mapper_USE_GDAL)
	# cf. src/gdal/CMakeLists.txt
	target_compile_definitions(georeferencing_t PRIVATE MAPPER_TEST_GDAL)
	target_link_libraries(georeferencing_t PRIVATE GDAL::GDAL)
endif()
add_unit_test(grid_t ../src/util/util)
add_unit_test(key_value_container_t ../src/util/key_value_container)
add_unit_test(locale_t ../src/util/translation_util)
add_unit_test(map_hub_workspace_t
	../src/collaboration/field_asset_store
	../src/collaboration/managed_map_workspace
	../src/collaboration/map_hub_read_only_document
	../src/collaboration/map_hub_api_client
	../src/collaboration/map_hub_credentials
	../src/collaboration/map_hub_device_authorization
	../src/collaboration/map_hub_imagery_catalog
	../src/collaboration/map_hub_sync_queue
	../src/collaboration/map_hub_workspace
	../src/collaboration/oom_json
	../src/collaboration/zstd_codec
	../src/core/document_path
)
target_link_libraries(map_hub_workspace_t PRIVATE Mapper::ImageryCore Mapper::ImageryNetwork Qt6::Network zstd::libzstd)
# Against a real Map Studio server; skipped unless MAPPER_MAP_STUDIO_TEST_URL
# and tokens are set (map-studio: tests/run_mapper_live_test.sh).
add_unit_test(map_studio_live_t
	../src/collaboration/map_hub_api_client
	../src/collaboration/zstd_codec
)
target_link_libraries(map_studio_live_t PRIVATE Qt6::Network zstd::libzstd)
add_unit_test(map_color_t ../src/core/map_color)
add_unit_test(ocd_t ../src/fileformats/ocd_types)
add_unit_test(ocd_parameter_stream_reader_t ../src/fileformats/ocd_parameter_stream_reader)
add_unit_test(qpainter_t)
add_unit_test(util_t ../src/util/util
	../src/settings
	../src/util/translation_util
)

# Low-level imagery contracts stay independent of the full Mapper runtime.
add_test_helper(arcgis_tile_service_t)
target_link_libraries(arcgis_tile_service_t PRIVATE Mapper::ImageryCore)
add_test_helper(imagery_core_t)
target_link_libraries(imagery_core_t PRIVATE Mapper::ImageryCore)
add_test_helper(manual_imagery_source_t)
target_link_libraries(manual_imagery_source_t PRIVATE Mapper::ImageryCore)
add_test_helper(oic_catalog_t)
target_link_libraries(oic_catalog_t PRIVATE Mapper::ImageryCore)
add_test_helper(imagery_catalog_store_t)
target_link_libraries(imagery_catalog_store_t PRIVATE Mapper::ImageryCore)
add_test_helper(imagery_catalog_repository_t)
target_link_libraries(imagery_catalog_repository_t PRIVATE
  Mapper::ImageryNetwork
  Qt6::Network
)
add_test_helper(imagery_network_permissions_t)
target_link_libraries(imagery_network_permissions_t PRIVATE
  Mapper::ImageryNetwork
)
add_test_helper(tile_network_manager_t)
target_link_libraries(tile_network_manager_t PRIVATE Mapper::ImageryNetwork Qt6::Network)

# Benchmarks
add_system_test(coord_xml_t MANUAL)

# System tests
add_system_test(file_format_t)
add_system_test(duplicate_equals_t)
add_system_test(frame_pipeline_t)
target_link_libraries(frame_pipeline_t PRIVATE Mapper::VelloPresentation)
if(Mapper_USE_GDAL)
	add_system_test(gdal_tiled_t)
	target_link_libraries(gdal_tiled_t PRIVATE mapper-gdal GDAL::GDAL)
	add_system_test(ogr_file_format_t)
	target_link_libraries(ogr_file_format_t PRIVATE mapper-gdal GDAL::GDAL)
	add_system_test(tile_matrix_set_gdal_t)
	target_link_libraries(tile_matrix_set_gdal_t PRIVATE mapper-gdal GDAL::GDAL Mapper::ImageryCore)
	add_system_test(mapper_vsi_t)
	target_link_libraries(mapper_vsi_t PRIVATE mapper-gdal GDAL::GDAL Mapper::ImageryNetwork Qt6::Network)
endif()
add_system_test(map_t)
add_system_test(map_hub_protocol_fixture_t)
add_system_test(map_merge_t)
# Two devices of one account against a real Map Studio server; skipped unless
# MAPPER_MAP_STUDIO_TEST_URL and a token are set (map-studio: tests/run_mapper_live_test.sh).
add_system_test(map_studio_sync_live_t)
target_link_libraries(map_hub_protocol_fixture_t PRIVATE SQLite3::SQLite3)
add_system_test(map_printer_t)
target_link_libraries(map_printer_t PRIVATE MapperTestUtils)
add_system_test(imagery_source_model_t)
add_system_test(object_t)
add_system_test(object_query_t)
add_system_test(online_raster_template_t)
add_system_test(online_imagery_dialog_t)
add_system_test(path_object_t)
add_system_test(raster_resource_manager_t)
add_system_test(template_layer_planner_t)
target_link_libraries(template_layer_planner_t PRIVATE Mapper::VelloBackend)
add_system_test(render_ir_t)
add_system_test(sketch_layer_t)
add_system_test(vello_renderer_t)
target_link_libraries(vello_renderer_t PRIVATE Mapper::VelloPresentation)
add_system_test(style_t)
add_system_test(symbol_set_t)
add_system_test(symbol_t)
target_link_libraries(symbol_t PRIVATE MapperTestUtils)
add_system_test(template_t)
add_system_test(tools_t)
add_system_test(track_t)  # Could be unit test, but needs Georeferencing
add_system_test(transform_t)
add_system_test(undo_manager_t)

# Hosted Windows runs these against one explicitly selected software D3D adapter.
# Keep the three GPU acceptance tests complete but serialize their device access.
set_tests_properties(
	frame_pipeline_t
	template_layer_planner_t
	vello_renderer_t
	PROPERTIES RESOURCE_LOCK mapper_gpu
)
# This test presents and activates a real native child window. Competing GUI
# tests can prevent the hosted window system from reporting it exposed.
set_tests_properties(frame_pipeline_t PROPERTIES RUN_SERIAL TRUE)
# This test coordinates a real loopback server, a dedicated Qt network thread,
# and deliberately held replies. Run it without competing test processes so
# hosted scheduler load cannot perturb its controlled delivery boundaries.
set_tests_properties(tile_network_manager_t PROPERTIES RUN_SERIAL TRUE)
if(Mapper_USE_GDAL)
	# Loopback range server plus deliberately held replies, like above.
	set_tests_properties(mapper_vsi_t PROPERTIES RUN_SERIAL TRUE)
endif()

# Manual parity helper used to compare exact upstream and modernization
# checkpoints without adding another product-facing export path.
add_executable(render_reference EXCLUDE_FROM_ALL render_reference.cpp)
mapper_target_defaults(render_reference)
target_link_libraries(render_reference PRIVATE Mapper_Common Qt6::Widgets)

add_executable(render_benchmark EXCLUDE_FROM_ALL render_benchmark.cpp)
mapper_target_defaults(render_benchmark)
target_link_libraries(render_benchmark PRIVATE Mapper_Common Qt6::Widgets)

add_executable(vello_benchmark EXCLUDE_FROM_ALL vello_benchmark.cpp)
mapper_target_defaults(vello_benchmark)
target_link_libraries(vello_benchmark PRIVATE
	Mapper_Common Mapper::VelloBackend Qt6::Widgets
)

add_executable(interaction_benchmark EXCLUDE_FROM_ALL interaction_benchmark.cpp)
mapper_target_defaults(interaction_benchmark)
target_link_libraries(interaction_benchmark PRIVATE
	Mapper_Common Mapper::VelloBackend Qt6::Widgets
)

if(Mapper_USE_GDAL)
	add_executable(raster_benchmark EXCLUDE_FROM_ALL raster_benchmark.cpp)
	mapper_target_defaults(raster_benchmark)
	target_link_libraries(raster_benchmark PRIVATE
		Mapper_Common Mapper::VelloBackend mapper-gdal GDAL::GDAL Qt6::Widgets
	)
endif()

if(TARGET mapper-sensors)
	add_system_test(sensors_t)
	target_link_libraries(sensors_t  PRIVATE mapper-sensors)
	foreach(lib Qt6::Positioning Qt6::Sensors)
		if(TARGET ${lib})
			target_link_libraries(sensors_t  PRIVATE ${lib})
		endif()
	endforeach()
endif()

if(TARGET mapper-gnss)
	add_system_test(gnss_protocol_t)
	target_link_libraries(gnss_protocol_t PRIVATE mapper-gnss)
	add_system_test(gnss_ui_t)
	target_link_libraries(gnss_ui_t PRIVATE mapper-gnss)
endif()

set(IOF_3_XSD_FILE "" CACHE FILEPATH "Path of the IOF Data Standard 3 XSD file")
if(IOF_3_XSD_FILE)
	find_program(XMLLINT NAMES xmllint)
	add_test(NAME validate_iof_course
		COMMAND "${XMLLINT}" --schema "${IOF_3_XSD_FILE}" "${CMAKE_CURRENT_SOURCE_DIR}/data/export/iof-3.0-course.xml"
	)
endif()

add_executable(map_widget_probe EXCLUDE_FROM_ALL map_widget_probe.cpp)
mapper_target_defaults(map_widget_probe)
target_link_libraries(map_widget_probe PRIVATE Mapper_Common Qt6::Test Qt6::Widgets)

add_executable(offscreen_snapshot EXCLUDE_FROM_ALL offscreen_snapshot.cpp)
mapper_target_defaults(offscreen_snapshot)
target_link_libraries(offscreen_snapshot PRIVATE
	Mapper_Common Mapper::VelloBackend Qt6::Widgets
)
