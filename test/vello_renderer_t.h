/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#ifndef OPENORIENTEERING_VELLO_RENDERER_T_H
#define OPENORIENTEERING_VELLO_RENDERER_T_H

#include <QObject>

class VelloRendererTest : public QObject
{
Q_OBJECT

private slots:
	void initTestCase();
	void typedEncoderRetainsImmutableScenes();
	void contentEncodingIsAsynchronous();
	void invalidImageReportsVelloReason();
	void offscreenOutputIsTightlyPacked();
	void missingNativeTargetIsRetriable();
	void offscreenGpuMatchesReference();
	void irValueTypesCrossTheBridgeIntact();
	void groupCompositionIsExactAcrossBatches();
	void imagesSurviveAnImagelessBatch();
	void cubicBezierRemainsCurvedOnGpu();
	void affineImageSourceCropMatchesReference();
	void premultipliedImageMatchesReference();
	void miterLimitOneMatchesReference();
	void selectionHandleGlyphsSurviveHighDpi();
	void mapCorpusMatchesReference();
	void nativeSurfaceLifecyclePresentsCurrentFrame();
	void nativeSurfacePresentsConsecutiveFrames();
	void gpuFaultsRecoverWithoutAborting();
};

#endif
