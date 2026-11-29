/*
 *    Copyright 2013 Thomas Schöps
 *    Copyright 2014-2026 Thomas Schöps, Kai Pastor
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

package org.openorienteering.mapper;

import android.app.AlertDialog;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.location.LocationManager;
import android.net.Uri;
import android.os.Bundle;
import android.os.PowerManager;
import android.provider.DocumentsContract;
import android.provider.Settings;
import android.view.Display;
import android.view.Surface;
import android.view.SurfaceView;
import android.view.TextureView;
import android.view.View;
import android.view.ViewGroup;

import java.lang.ref.WeakReference;
import java.util.WeakHashMap;

import org.qtproject.qt.android.bindings.QtActivity;


/** Android platform integration which is not provided by Qt. */
public class MapperActivity extends QtActivity
{
	private static MapperActivity instance;
	private static boolean serviceStarted;
	private static boolean optimizationRequestDone;
	private static final WeakHashMap<TextureView, WeakReference<Surface>> textureViewSurfaces =
		new WeakHashMap<>();
	private static final WeakHashMap<ViewGroup, WeakReference<SurfaceView>> nativeSurfaceViews =
		new WeakHashMap<>();

	private String yesString;
	private String noString;
	private String gpsDisabledString;

	@Override
	public void onCreate(Bundle savedInstanceState)
	{
		super.onCreate(savedInstanceState);
		instance = this;
	}

	/** The current activity instance, or null before onCreate. */
	public static MapperActivity currentActivity()
	{
		return instance;
	}
	
	/** Preserve a document intent delivered to the single activity instance. */
	@Override
	public void onNewIntent(Intent intent)
	{
		super.onNewIntent(intent);
		setIntent(intent);
	}

	/** Return a pending document URI once. */
	public String takeIntentUri()
	{
		Intent intent = getIntent();
		if (intent == null)
			return "";

		String action = intent.getAction();
		Uri uri = intent.getData();
		setIntent(null);
		if ((Intent.ACTION_EDIT.equals(action) || Intent.ACTION_VIEW.equals(action)) && uri != null)
		{
			int flags = intent.getFlags()
				& (Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
			if ((intent.getFlags() & Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION) != 0
			    && flags != 0)
			{
				try
				{
					getContentResolver().takePersistableUriPermission(uri, flags);
				}
				catch (SecurityException ignored)
				{
					// Some providers advertise persistence but reject the request.
				}
			}
			return uri.toString();
		}
		return "";
	}

	private static final int OPEN_DOCUMENT_REQUEST = 0x4d4f;  // "MO"
	private static final Object openDocumentLock = new Object();
	private static boolean openDocumentPending;
	private static String openDocumentResult;

	/**
	 * Show the system document picker, starting at initialUri when it is not
	 * empty. Qt's own file dialog passes the initial location as a String
	 * extra, which the picker ignores: it reads EXTRA_INITIAL_URI only as a
	 * Uri. mimeTypeList is comma-separated. Poll takeOpenDocumentResult()
	 * for the outcome.
	 */
	public static boolean openDocument(String mimeTypeList, String initialUri)
	{
		final MapperActivity activity = instance;
		if (activity == null)
			return false;
		final String[] mimeTypes = mimeTypeList == null || mimeTypeList.isEmpty()
			? new String[0] : mimeTypeList.split(",");
		synchronized (openDocumentLock)
		{
			openDocumentPending = true;
			openDocumentResult = null;
		}
		activity.runOnUiThread(() -> {
			Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
			intent.addCategory(Intent.CATEGORY_OPENABLE);
			intent.setType(mimeTypes.length == 1 ? mimeTypes[0] : "*/*");
			if (mimeTypes.length > 0)
				intent.putExtra(Intent.EXTRA_MIME_TYPES, mimeTypes);
			if (initialUri != null && !initialUri.isEmpty())
				intent.putExtra(DocumentsContract.EXTRA_INITIAL_URI, Uri.parse(initialUri));
			try
			{
				activity.startActivityForResult(intent, OPEN_DOCUMENT_REQUEST);
			}
			catch (ActivityNotFoundException e)
			{
				finishOpenDocument("");
			}
		});
		return true;
	}

	/** The picked document URI, "" when cancelled, or null while the picker is open. */
	public static String takeOpenDocumentResult()
	{
		synchronized (openDocumentLock)
		{
			if (openDocumentPending)
				return null;
			String result = openDocumentResult == null ? "" : openDocumentResult;
			openDocumentResult = null;
			return result;
		}
	}

	private static void finishOpenDocument(String uri)
	{
		synchronized (openDocumentLock)
		{
			openDocumentResult = uri;
			openDocumentPending = false;
		}
	}

	@Override
	protected void onActivityResult(int requestCode, int resultCode, Intent data)
	{
		if (requestCode != OPEN_DOCUMENT_REQUEST)
		{
			super.onActivityResult(requestCode, resultCode, data);
			return;
		}
		String result = "";
		Uri uri = data == null ? null : data.getData();
		if (resultCode == RESULT_OK && uri != null)
		{
			int flags = data.getFlags()
				& (Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
			if (flags != 0)
			{
				try
				{
					getContentResolver().takePersistableUriPermission(uri, flags);
				}
				catch (SecurityException ignored)
				{
					// Some providers grant access without offering persistence.
				}
			}
			result = uri.toString();
		}
		finishOpenDocument(result);
	}

	/** Offer the system battery-optimization exemption required by live tracking. */
	private void requestIgnoreBatteryOptimizations()
	{
		if (optimizationRequestDone)
			return;

		PowerManager powerManager = (PowerManager)getSystemService(POWER_SERVICE);
		if (powerManager != null && !powerManager.isIgnoringBatteryOptimizations(getPackageName()))
		{
			Intent intent = new Intent(Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS);
			intent.setData(Uri.parse("package:" + getPackageName()));
			startActivity(intent);
		}
		optimizationRequestDone = true;
	}

	/** Prompt the user to enable location services when the GPS provider is off. */
	public static void checkGPSEnabled()
	{
		LocationManager locationManager =
			(LocationManager)instance.getSystemService(LOCATION_SERVICE);
		if (locationManager == null
		    || locationManager.isProviderEnabled(LocationManager.GPS_PROVIDER))
		{
			return;
		}

		instance.runOnUiThread(() -> new AlertDialog.Builder(instance)
			.setMessage(instance.gpsDisabledString)
			.setPositiveButton(instance.yesString, (dialog, which) ->
				instance.startActivity(new Intent(Settings.ACTION_LOCATION_SOURCE_SETTINGS)))
			.setNegativeButton(instance.noString, null)
			.show());
	}

	public static void setTranslatableStrings(
		String yesString,
		String noString,
		String gpsDisabledString)
	{
		instance.yesString = yesString;
		instance.noString = noString;
		instance.gpsDisabledString = gpsDisabledString;
	}

	public static void lockOrientation()
	{
		instance.setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_LOCKED);
	}

	public static void unlockOrientation()
	{
		instance.setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED);
	}

	public static int getDisplayRotation()
	{
		Display display = instance.getWindow().getDecorView().getDisplay();
		return display == null ? 0 : display.getRotation();
	}

	/**
	 * Return a public Android Surface for a Qt child QWindow.
	 * Qt does not create a native surface for a bare Vulkan QWindow, so install
	 * a SurfaceView in Mapper's render-only child window when needed.
	 */
	public static Surface nativeSurfaceForQtWindow(Object qtWindow)
	{
		if (!(qtWindow instanceof View))
			return null;
		View view = (View)qtWindow;
		Surface surface = findSurface(view);
		if (surface != null || !(view instanceof ViewGroup))
			return surface;

		ViewGroup group = (ViewGroup)view;
		WeakReference<SurfaceView> reference = nativeSurfaceViews.get(group);
		SurfaceView surfaceView = reference == null ? null : reference.get();
		if (surfaceView == null)
		{
			surfaceView = new SurfaceView(group.getContext());
			surfaceView.setClickable(false);
			surfaceView.setFocusable(false);
			nativeSurfaceViews.put(group, new WeakReference<>(surfaceView));
			android.util.Log.w("MapperDiag", "installed SurfaceView in " + group);
			group.addView(surfaceView, 0, new ViewGroup.LayoutParams(
				ViewGroup.LayoutParams.MATCH_PARENT,
				ViewGroup.LayoutParams.MATCH_PARENT));
		}
		surface = surfaceView.getHolder().getSurface();
		return surface != null && surface.isValid() ? surface : null;
	}

	/**
	 * Remove the SurfaceView installed by nativeSurfaceForQtWindow().
	 * When Qt destroys the child window, it only hides its view, and a
	 * SurfaceView whose ancestor is hidden keeps its layer on screen (seen
	 * on Android 11): the last map frame then covered the home screen.
	 */
	public static void releaseNativeSurfaceForQtWindow(Object qtWindow)
	{
		android.util.Log.w("MapperDiag", "release " + qtWindow + " tracked " + nativeSurfaceViews.size());
		if (!(qtWindow instanceof ViewGroup))
			return;
		ViewGroup group = (ViewGroup)qtWindow;
		WeakReference<SurfaceView> reference = nativeSurfaceViews.remove(group);
		SurfaceView surfaceView = reference == null ? null : reference.get();
		if (surfaceView != null)
			group.removeView(surfaceView);
	}

	private static Surface findSurface(View view)
	{
		if (view instanceof SurfaceView)
		{
			Surface surface = ((SurfaceView)view).getHolder().getSurface();
			return surface != null && surface.isValid() ? surface : null;
		}
		if (view instanceof TextureView)
		{
			TextureView textureView = (TextureView)view;
			WeakReference<Surface> reference = textureViewSurfaces.get(textureView);
			Surface surface = reference == null ? null : reference.get();
			if (surface != null && surface.isValid())
				return surface;
			if (!textureView.isAvailable() || textureView.getSurfaceTexture() == null)
				return null;
			surface = new Surface(textureView.getSurfaceTexture());
			textureViewSurfaces.put(textureView, new WeakReference<>(surface));
			return surface.isValid() ? surface : null;
		}
		if (view instanceof ViewGroup)
		{
			ViewGroup group = (ViewGroup)view;
			for (int index = 0; index < group.getChildCount(); ++index)
			{
				Surface surface = findSurface(group.getChildAt(index));
				if (surface != null)
					return surface;
			}
		}
		return null;
	}

	public static void startService(String message)
	{
		if (serviceStarted)
			return;

		serviceStarted = true;
		Intent intent = new Intent(instance, MapperService.class);
		intent.putExtra(MapperService.MESSAGE_EXTRA, message);
		instance.startForegroundService(intent);
		instance.requestIgnoreBatteryOptimizations();
	}

	public static void stopService()
	{
		if (!serviceStarted)
			return;

		instance.stopService(new Intent(instance, MapperService.class));
		serviceStarted = false;
	}
}
