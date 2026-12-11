/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#ifndef OPENORIENTEERING_MAP_MERGE_T_H
#define OPENORIENTEERING_MAP_MERGE_T_H

#include <QObject>

class MapMergeTest : public QObject
{
	Q_OBJECT

private slots:
	void initTestCase();
	void combinesEditsToDifferentObjects();
	void combinesAdditionsAndDeletions();
	void identicalEditsAreNotConflicts();
	void sameObjectChangedTwiceIsAConflict();
	void deleteAgainstEditIsAConflict();
	void symbolChangeTravelsWithTheOtherSidesEdits();
	void symbolChangesOnBothSidesAreNotMergeable();
	void unrelatedIdentitiesAreNotMergeable();
	void symbolVisibilityIsNotAChange();
	void partRenameTravels();
	void templatePathsAreEachDevicesOwn();
	void ignoresHarmlessXmlFormattingDifferencesAndMergesByUuid();
	void partMoveCombinesWithDisjointEdits();
};

#endif
