/*
 * phone_widget.java -- hull-phone-widget.apk, the home screen on which
 * `hull exec ID -- widget` stands an app's widget (project.md section 5.4),
 * a phone's own launcher being one a program cannot give it to. It holds
 * the widget as every launcher does, so the app gets the broadcasts it
 * would, onEnabled(), onAppWidgetOptionsChanged(), onUpdate() and
 * onDeleted(), and what it draws stands in the middle of the screen, over
 * the wallpaper and behind an app, to be touched and to be seen.
 *
 * hull installs it, lets it hold widgets, `appwidget grantbind`, and makes
 * it the home, `cmd package set-home-activity`; then:
 *
 *	am start -n se.vibes.hull.widget/.phone_widget\$home \
 *	        --es widget PACKAGE[/CLASS] --es size WIDTHxHEIGHT --es ask N
 *	am broadcast -n se.vibes.hull.widget/.phone_widget\$list
 *
 * WIDTHxHEIGHT is in dp, the widget's own least size without it. Once the
 * app has drawn the widget and a touch would reach it the log has "N ready PACKAGE/CLASS X Y WIDTH
 * HEIGHT", in the screen's pixels, under hull-widget, or "N failed: WHY".
 * The broadcast's result is every widget there is.
 */
package se.vibes.hull.widget;

import android.app.Activity;
import android.appwidget.AppWidgetHost;
import android.appwidget.AppWidgetHostView;
import android.appwidget.AppWidgetManager;
import android.appwidget.AppWidgetProviderInfo;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.os.Bundle;
import android.util.Log;
import android.view.Gravity;
import android.widget.FrameLayout;
import android.widget.RemoteViews;
import java.util.ArrayList;
import java.util.List;

public class phone_widget {
	static final String TAG = "hull-widget";
	static final int HOST = 1;
	static boolean entered;         /* the home screen, with nothing left over it */

	static class refused extends Exception {
		refused(String why) { super(why); }
	}

	static String name(AppWidgetProviderInfo w) {
		return w.provider.flattenToShortString();
	}

	static AppWidgetProviderInfo find(Context context, String asked) throws refused {
		int slash = asked.indexOf('/');
		String owner = slash < 0 ? asked : asked.substring(0, slash);
		ComponentName one = slash < 0 ? null : ComponentName.unflattenFromString(asked);
		List<AppWidgetProviderInfo> found = new ArrayList<>();
		StringBuilder names = new StringBuilder();

		for (AppWidgetProviderInfo w : AppWidgetManager.getInstance(context).getInstalledProviders()) {
			if (!w.provider.getPackageName().equals(owner))
				continue;
			names.append(' ').append(name(w));
			if (one == null || w.provider.equals(one))
				found.add(w);
		}
		if (names.length() == 0)
			throw new refused(owner + " has no widget, or is not installed");
		if (found.isEmpty())
			throw new refused("no such widget; " + owner + " has" + names);
		if (found.size() > 1)
			throw new refused(owner + " has several, name one:" + names);
		return found.get(0);
	}

	/* A widget that tells when the app has drawn it: until then it shows
	 * its first layout, or nothing, or for an app never run, "stopped", a
	 * mask of Android's own (15 on), on which a touch opens nothing. That
	 * one comes as the app's do, but of the package "android". */
	static class told_view extends AppWidgetHostView {
		/* What Android starts an app with lies over the screen at first
		 * and takes a touch; past this long, in turns of 50 ms, the word of
		 * its end is not awaited more. */
		static final int ENTERS = 100;
		final String name;
		int waited;
		String ask;

		told_view(Context context, String name) {
			super(context);
			this.name = name;
		}

		@Override public void updateAppWidget(RemoteViews views) {
			super.updateAppWidget(views);
			if (views == null || ask == null)
				return;
			if (name.startsWith(views.getPackage() + "/"))
				post(this::tell);
			else
				Log.i(TAG, ask + " waits: a mask of " + views.getPackage() + " over " + name);
		}

		void tell() {
			int[] corner = new int[2];

			if (ask == null)
				return;
			if (!isLaidOut() || isLayoutRequested() || !hasWindowFocus() || (!entered && waited++ < ENTERS)) {
				postDelayed(this::tell, 50);
				return;
			}
			getLocationOnScreen(corner);
			Log.i(TAG, ask + " ready " + name + " " + corner[0] + " " + corner[1] + " " + getWidth() + " " +
			      getHeight());
			ask = null;
		}
	}

	static class told_host extends AppWidgetHost {
		String ask;

		told_host(Context context) { super(context, HOST); }
		@Override protected AppWidgetHostView onCreateView(Context context, int id, AppWidgetProviderInfo widget) {
			told_view view = new told_view(context, name(widget));
			view.ask = ask;
			ask = null;
			return view;
		}
	}

	public static class home extends Activity {
		told_host host;
		FrameLayout screen;

		@Override protected void onCreate(Bundle saved) {
			super.onCreate(saved);
			screen = new FrameLayout(this);
			setContentView(screen);
			host = new told_host(this);
			/* What it held is held still after a restart of the phone; a
			 * widget asked for replaces it, once. */
			if (saved != null || !asked(getIntent()))
				again();
		}

		@Override protected void onNewIntent(Intent intent) {
			super.onNewIntent(intent);
			asked(intent);
		}

		@Override protected void onStart() {
			super.onStart();
			host.startListening();
		}

		@Override public void onEnterAnimationComplete() {
			super.onEnterAnimationComplete();
			entered = true;
		}

		@Override protected void onStop() {
			super.onStop();
			entered = false;
			host.stopListening();
		}

		/* Back goes nowhere from a home screen. */
		@Override public void onBackPressed() { }

		boolean asked(Intent intent) {
			String widget = intent.getStringExtra("widget");
			String ask = intent.getStringExtra("ask");

			if (widget == null)
				return false;
			try {
				bind(widget, intent.getStringExtra("size"), ask);
			} catch (refused | RuntimeException e) {
				Log.i(TAG, ask + " failed: " + (e instanceof refused ? e.getMessage() : e.toString()));
			}
			return true;
		}

		void bind(String asked, String size, String ask) throws refused {
			AppWidgetProviderInfo widget = find(this, asked);
			float dp = getResources().getDisplayMetrics().density;
			int width = Math.round(widget.minWidth / dp);
			int height = Math.round(widget.minHeight / dp);
			SharedPreferences kept = getSharedPreferences("widget", MODE_PRIVATE);

			if (size != null) {
				if (!size.matches("[1-9][0-9]{0,3}x[1-9][0-9]{0,3}"))
					throw new refused("a widget's size is WIDTHxHEIGHT in dp, as 180x110, and not " + size);
				width = Integer.parseInt(size.substring(0, size.indexOf('x')));
				height = Integer.parseInt(size.substring(size.indexOf('x') + 1));
			}
			Bundle options = new Bundle();
			options.putInt(AppWidgetManager.OPTION_APPWIDGET_MIN_WIDTH, width);
			options.putInt(AppWidgetManager.OPTION_APPWIDGET_MAX_WIDTH, width);
			options.putInt(AppWidgetManager.OPTION_APPWIDGET_MIN_HEIGHT, height);
			options.putInt(AppWidgetManager.OPTION_APPWIDGET_MAX_HEIGHT, height);
			options.putInt(AppWidgetManager.OPTION_APPWIDGET_HOST_CATEGORY,
			               AppWidgetProviderInfo.WIDGET_CATEGORY_HOME_SCREEN);

			screen.removeAllViews();
			if (kept.contains("id"))
				host.deleteAppWidgetId(kept.getInt("id", 0));
			int id = host.allocateAppWidgetId();
			if (!AppWidgetManager.getInstance(this).bindAppWidgetIdIfAllowed(id, widget.provider, options)) {
				host.deleteAppWidgetId(id);
				kept.edit().clear().commit();
				throw new refused("Android did not let the home screen hold a widget");
			}
			kept.edit().putInt("id", id).putInt("width", width).putInt("height", height).commit();
			stand(id, widget, width, height, ask);
		}

		void again() {
			SharedPreferences kept = getSharedPreferences("widget", MODE_PRIVATE);
			int id = kept.getInt("id", 0);
			AppWidgetProviderInfo widget = id == 0 ? null : AppWidgetManager.getInstance(this).getAppWidgetInfo(id);

			if (widget != null)
				stand(id, widget, kept.getInt("width", 0), kept.getInt("height", 0), null);
		}

		void stand(int id, AppWidgetProviderInfo widget, int width, int height, String ask) {
			float dp = getResources().getDisplayMetrics().density;

			host.ask = ask;
			screen.addView(host.createView(getApplicationContext(), id, widget),
			               new FrameLayout.LayoutParams(Math.round(width * dp), Math.round(height * dp),
			                                            Gravity.CENTER));
		}
	}

	public static class list extends BroadcastReceiver {
		@Override public void onReceive(Context context, Intent intent) {
			StringBuilder names = new StringBuilder();

			for (AppWidgetProviderInfo w : AppWidgetManager.getInstance(context).getInstalledProviders())
				names.append(names.length() > 0 ? " " : "").append(name(w));
			setResultData(names.toString());
		}
	}
}
