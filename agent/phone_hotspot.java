/*
 * phone_hotspot.java -- the switch "Wi-Fi hotspot" of an emulated phone's
 * Settings, from a command line (project.md section 5.4). Pushed into the
 * phone by hull and run there by app_process as the shell user:
 *
 *	CLASSPATH=/data/local/tmp/hull-phone-hotspot.dex app_process / phone_hotspot on SSID [PASSWORD]
 *	CLASSPATH=... app_process / phone_hotspot off
 *
 * `cmd wifi start-softap` is the radio alone: who joins it is given no
 * address and led nowhere. Tethering is what the switch uses, its API the
 * system's, so it is reached by reflection; the shell user holds its
 * permissions. The name and password are written as the phone's own, as
 * Settings writes them: WPA2, or open with no password, at 2.4 GHz.
 *
 * It says "on: ADDRESS on wlan0" or "off" once it is so, or "failed: WHY" on
 * its standard error, and exits 0 or 1.
 */

import android.content.AttributionSource;
import android.content.Context;
import android.net.wifi.SoftApConfiguration;
import android.net.wifi.WifiManager;
import android.os.Looper;
import android.os.Process;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.NetworkInterface;
import java.util.Collections;
import java.util.concurrent.Executor;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;

public class phone_hotspot {
	/* The hidden constants of TetheringManager and SoftApConfiguration. */
	static final int TETHERING_WIFI = 0;
	static final int SECURITY_TYPE_OPEN = 0;
	static final int SECURITY_TYPE_WPA2_PSK = 1;
	static final int BAND_2GHZ = 1;

	static final int WIFI_AP_STATE_DISABLED = 11;
	static final int WIFI_AP_STATE_ENABLED = 13;

	/* The system's context under the shell's name: a package that is not
	 * the uid's is refused, and the managers ask the context itself, not
	 * one wrapped round it. */
	static Context shell_context() throws Exception {
		Class<?> thread_class = Class.forName("android.app.ActivityThread");
		Object thread = thread_class.getMethod("systemMain").invoke(null);
		Context context = (Context)thread_class.getMethod("getSystemContext").invoke(thread);
		Field source = context.getClass().getDeclaredField("mAttributionSource");

		source.setAccessible(true);
		source.set(context, new AttributionSource.Builder(Process.myUid())
		        .setPackageName(Process.myUid() == Process.ROOT_UID ? "android" : "com.android.shell").build());
		return context;
	}

	/* Whether the hotspot came to be in that state within 30 s. */
	static boolean becomes(WifiManager wifi, int state) throws Exception {
		Method now = WifiManager.class.getMethod("getWifiApState");

		for (int i = 0; i < 150; i++) {
			if ((Integer)now.invoke(wifi) == state)
				return true;
			Thread.sleep(200);
		}
		return false;
	}

	/* Its address on its own network, which it gives others theirs by. */
	static String address() throws Exception {
		for (int i = 0; i < 100; i++) {
			for (NetworkInterface one : Collections.list(NetworkInterface.getNetworkInterfaces()))
				if (one.getName().startsWith("wlan") || one.getName().startsWith("ap"))
					for (InetAddress a : Collections.list(one.getInetAddresses()))
						if (a instanceof Inet4Address)
							return a.getHostAddress() + " on " + one.getName();
			Thread.sleep(200);
		}
		return null;
	}

	static void configure(WifiManager wifi, String ssid, String password) throws Exception {
		Class<?> builder_class = Class.forName("android.net.wifi.SoftApConfiguration$Builder");
		Object builder = builder_class.getConstructor().newInstance();

		builder_class.getMethod("setSsid", String.class).invoke(builder, ssid);
		builder_class.getMethod("setPassphrase", String.class, int.class)
		             .invoke(builder, password, password == null ? SECURITY_TYPE_OPEN : SECURITY_TYPE_WPA2_PSK);
		builder_class.getMethod("setBand", int.class).invoke(builder, BAND_2GHZ);
		Object configuration = builder_class.getMethod("build").invoke(builder);
		if (!(Boolean)WifiManager.class.getMethod("setSoftApConfiguration", SoftApConfiguration.class)
		        .invoke(wifi, configuration))
			throw new Exception("Android refused the hotspot's name or password");
	}

	static String start(Object tethering) throws Exception {
		Class<?> manager = Class.forName("android.net.TetheringManager");
		Class<?> request_class = Class.forName("android.net.TetheringManager$TetheringRequest");
		Class<?> builder_class = Class.forName("android.net.TetheringManager$TetheringRequest$Builder");
		Class<?> callback_class = Class.forName("android.net.TetheringManager$StartTetheringCallback");
		LinkedBlockingQueue<String> answers = new LinkedBlockingQueue<>();
		Object builder = builder_class.getConstructor(int.class).newInstance(TETHERING_WIFI);

		/* A carrier's check of the subscription has no carrier to ask. */
		builder_class.getMethod("setExemptFromEntitlementCheck", boolean.class).invoke(builder, true);
		builder_class.getMethod("setShouldShowEntitlementUi", boolean.class).invoke(builder, false);
		Object callback = Proxy.newProxyInstance(phone_hotspot.class.getClassLoader(),
		        new Class<?>[] { callback_class }, (self, method, given) -> {
			switch (method.getName()) {
			case "onTetheringStarted": answers.add("on"); return null;
			case "onTetheringFailed":  answers.add("failed: Android's tethering error " + given[0]); return null;
			case "hashCode":           return System.identityHashCode(self);
			case "equals":             return self == given[0];
			default:                   return "hull's hotspot";
			}
		});
		manager.getMethod("startTethering", request_class, Executor.class, callback_class)
		       .invoke(tethering, builder_class.getMethod("build").invoke(builder), (Executor)Runnable::run, callback);
		String answer = answers.poll(40, TimeUnit.SECONDS);
		return answer != null ? answer : "failed: Android did not say within 40 s whether the hotspot is on";
	}

	public static void main(String[] args) {
		String said;

		try {
			Looper.prepareMainLooper();
			Context context = shell_context();
			Object tethering = context.getSystemService("tethering");
			WifiManager wifi = (WifiManager)context.getSystemService(Context.WIFI_SERVICE);

			/* One that is on already is begun again, by its new name. */
			tethering.getClass().getMethod("stopTethering", int.class).invoke(tethering, TETHERING_WIFI);
			if (!becomes(wifi, WIFI_AP_STATE_DISABLED)) {
				said = "failed: Android did not switch its hotspot off within 30 s";
			} else if (args.length >= 2 && args[0].equals("on")) {
				configure(wifi, args[1], args.length > 2 ? args[2] : null);
				said = start(tethering);
				if (said.equals("on")) {
					String where = becomes(wifi, WIFI_AP_STATE_ENABLED) ? address() : null;
					said = where != null ? "on: " + where :
					       "failed: the hotspot had no address 20 s after Android called it on";
				}
			} else {
				said = "off";
			}
		} catch (InvocationTargetException e) {
			said = "failed: " + e.getCause();
		} catch (Exception e) {
			said = "failed: " + e;
		}
		(said.startsWith("failed") ? System.err : System.out).println(said);
		System.out.flush();
		/* Android's own threads in this process would keep it. */
		System.exit(said.startsWith("failed") ? 1 : 0);
	}
}
