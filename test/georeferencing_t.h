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

#ifndef OPENORIENTEERING_GEOREFERENCING_TEST_H
#define OPENORIENTEERING_GEOREFERENCING_TEST_H

#include <QObject>
#include <QString>


/**
 * @test Tests the Georeferencing class.
 */
class GeoreferencingTest: public QObject
{
Q_OBJECT
	
private slots:
	/**
	 * Initializes shared data.
	 */
	void initTestCase();
	
	/**
	 * Tests the behaviour for unset projected CRS.
	 */
	void testEmptyProjectedCRS();
	
	/**
	 * Tests supported state changes.
	 */
	void testStateChanges();
	
	/**
	 * Tests the effect of a grid scale factor.
	 */
	void testGridScaleFactor();
	
	void testGridScaleFactor_data();
	
	/**
	 * Tests whether Georeferencing supports particular projected CRS.
	 */
	void testCRS();
	
	void testCRS_data();
	
	/**
	 * Tests CRS templates.
	 */
	void testCRSTemplates();
	
	/**
	 * Tests whether Georeferencing can convert geographic coordinates to
	 * projected coordinates and vice versa for a collection of known points.
	 */
	void testProjection();
	
	void testProjection_data();
	
	/**
	 * Tests whether the `proj_context_set_file_finder()` function is working.
	 * 
	 * Mapper relies on this function to extract data files on Android.
	 * This test covers this function in native builds.
	 */
	void testProjContextSetFileFinder();
	
	/**
	 * Tests geographic frame and coordinate epoch support (ITRF2014 vs. the
	 * legacy WGS84 ensemble interpretation of geographic coordinates).
	 */
	void testGeographicFrame();

	/**
	 * Tests building and using PROJ transformations concurrently from
	 * several threads (per-thread PROJ contexts).
	 */
	void testConcurrentProjTransforms();

	/**
	 * Tests the report of the coordinate operation used in frame mode.
	 */
	void testGeographicOperationInfo();

	/**
	 * Tests that a geographic frame without coordinate epoch keeps its
	 * transformation and state, with an informative note only.
	 */
	void testFrameWithoutEpoch();

	/**
	 * Tests that a georeferencing with an enhanced CRS spec and one with the
	 * same legacy spec only (e.g. a template's) agree in projected coordinates.
	 */
	void testEnhancedCrsWithLegacyTemplate();

	/**
	 * Tests the grid compensation (proj_factors) against finite differences.
	 */
	void testGridCompensationFactors();

	void testGridCompensationFactors_data();

	/**
	 * Tests the exact EPSG equivalence used for ESRI CRS codes in imagery.
	 */
	void testEquivalentEpsgCode();

	void testEquivalentEpsgCode_data();

	/**
	 * Tests that imagery CRS identities (ESRI codes without an EPSG
	 * equivalent, EPSG:4326 for OGC CRS84) transform with the east-west
	 * coordinate first.
	 */
	void testImageryCrsAxisOrder();

	/**
	 * Tests the determination of the UTM zone from the given latitude and longitude.
	 */
	void testUTMZoneCalculation();
	
	void testUTMZoneCalculation_data();
};

#endif
