/*
 * phone_probe.java -- what an app on an emulated phone reads of its
 * hardware, by the APIs an app uses (project.md section 5.4, "What keeps
 * an ordinary app from running"). Run in the phone by app_process, as
 * root, with the system's own context, so no APK is installed:
 *
 *	CLASSPATH=/data/local/tmp/phone_probe.dex app_process / phone_probe WHAT ...
 *
 *	drm                   Widevine and ClearKey, and the security level
 *	record SECONDS FILE   the microphone by AudioRecord, 48 kHz mono 16-bit
 *	sensor TYPE...        each sensor's first value by SensorManager, in 5 s
 *	camera ID SECONDS     a camera's preview by Camera2 into an ImageReader;
 *	                      `back` and `front` name the first that faces so
 *
 * Each says what it found on one line a thing, for a test to grep. Every
 * wait is bounded; the program exits when done.
 */

import android.content.Context;
import android.graphics.ImageFormat;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.media.AudioFormat;
import android.media.AudioRecord;
import android.media.Image;
import android.media.ImageReader;
import android.media.MediaDrm;
import android.media.MediaRecorder;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import java.io.FileOutputStream;
import java.lang.reflect.Field;
import java.lang.reflect.Modifier;
import java.nio.ByteBuffer;
import java.util.Arrays;
import java.util.UUID;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

public class phone_probe {
	static Context context;

	public static void main(String[] args) throws Exception {
		/* The system's context, as system_server has it: what MediaDrm
		 * names as its package, and what the managers are had from. */
		Looper.prepareMainLooper();
		Object thread = Class.forName("android.app.ActivityThread").getMethod("systemMain").invoke(null);
		context = (Context)thread.getClass().getMethod("getSystemContext").invoke(thread);
		String what = args.length > 0 ? args[0] : "";
		if (what.equals("drm"))
			drm();
		else if (what.equals("record") && args.length == 3)
			record(Integer.parseInt(args[1]), args[2]);
		else if (what.equals("sensor"))
			sensor(Arrays.copyOfRange(args, 1, args.length));
		else if (what.equals("camera") && args.length == 3)
			camera(args[1], Integer.parseInt(args[2]));
		else
			System.out.println("usage: phone_probe drm | record SECONDS FILE | sensor TYPE... | camera ID SECONDS");
		System.exit(0);
	}

	static void drm() {
		UUID widevine = new UUID(0xedef8ba979d64aceL, 0xa3c827dcd51d21edL);
		UUID clearkey = new UUID(0xe2719d58a985b3c9L, 0x781ab030af78d30eL);
		System.out.println("widevine supported " + MediaDrm.isCryptoSchemeSupported(widevine));
		System.out.println("clearkey supported " + MediaDrm.isCryptoSchemeSupported(clearkey));
		if (!MediaDrm.isCryptoSchemeSupported(widevine))
			return;
		try {
			MediaDrm drm = new MediaDrm(widevine);
			for (String p : new String[] { "vendor", "version", "securityLevel", "systemId", "hdcpLevel" }) {
				try {
					System.out.println("widevine " + p + " " + drm.getPropertyString(p));
				} catch (Exception e) {
					System.out.println("widevine " + p + " unknown: " + e);
				}
			}
			drm.close();
		} catch (Exception e) {
			System.out.println("widevine not opened: " + e);
		}
	}

	static void record(int seconds, String path) throws Exception {
		int rate = 48000;
		int least = AudioRecord.getMinBufferSize(rate, AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT);
		AudioRecord recorder = new AudioRecord(MediaRecorder.AudioSource.MIC, rate, AudioFormat.CHANNEL_IN_MONO,
		                                       AudioFormat.ENCODING_PCM_16BIT, Math.max(least, rate));
		if (recorder.getState() != AudioRecord.STATE_INITIALIZED) {
			System.out.println("record not initialized");
			return;
		}
		byte[] heard = new byte[rate * 2 * seconds];
		int got = 0;
		long start = System.nanoTime();
		long first = 0;
		recorder.startRecording();
		while (got < heard.length) {
			int n = recorder.read(heard, got, Math.min(4800, heard.length - got));
			if (n <= 0) {
				System.out.println("record read returned " + n + " after " + got + " bytes");
				break;
			}
			got += n;
			/* The pace from the first sound on: what comes before it is
			 * Android's opening of a microphone. */
			if (first == 0)
				first = System.nanoTime();
		}
		long took = (System.nanoTime() - first) / 1000000L;
		recorder.stop();
		recorder.release();
		/* Its loudest sample, and how often it crosses zero going up:
		 * a tone's frequency, times the seconds. */
		int peak = 0;
		int rising = 0;
		int before = 0;
		for (int i = 0; i + 1 < got; i += 2) {
			int v = (short)((heard[i] & 0xff) | (heard[i + 1] << 8));
			peak = Math.max(peak, Math.abs(v));
			if (before < 0 && v >= 0)
				rising++;
			before = v;
		}
		System.out.println("record bytes " + got + " seconds " + (got / 2.0 / rate) + " opened_ms " + (first - start) / 1000000L +
		                   " wall_ms " + took +
		                   " peak " + peak + " rising " + rising);
		FileOutputStream out = new FileOutputStream(path);
		out.write(heard, 0, got);
		out.close();
	}

	static void sensor(String[] types) throws Exception {
		SensorManager sensors = (SensorManager)context.getSystemService(Context.SENSOR_SERVICE);
		for (String type : types) {
			Sensor s = sensors.getDefaultSensor(Integer.parseInt(type));
			if (s == null) {
				System.out.println("sensor " + type + " none");
				continue;
			}
			final StringBuilder seen = new StringBuilder();
			final CountDownLatch got = new CountDownLatch(1);
			HandlerThread thread = new HandlerThread("sensor");
			thread.start();
			SensorEventListener listener = new SensorEventListener() {
				public void onSensorChanged(SensorEvent e) {
					synchronized (seen) {
						/* The emulator's HAL begins with -1e30 for a value it
						 * does not have: what comes after it is waited for. */
						if (seen.length() == 0 || seen.toString().equals(" -1.0E30")) {
							seen.setLength(0);
							for (float v : e.values)
								seen.append(' ').append(v);
						}
						if (e.values[0] > -1e29f)
							got.countDown();
					}
				}
				public void onAccuracyChanged(Sensor x, int accuracy) {}
			};
			sensors.registerListener(listener, s, SensorManager.SENSOR_DELAY_FASTEST, new Handler(thread.getLooper()));
			got.await(5, TimeUnit.SECONDS);
			sensors.unregisterListener(listener);
			thread.quitSafely();
			synchronized (seen) {
				System.out.println("sensor " + type + " " + s.getName().replace(' ', '_') + " =" + seen);
			}
		}
	}

	static volatile String last = "none";
	static int blue = -1;
	static int turns;

	static int mean(ByteBuffer b, int stride, int pixel, int width, int height) {
		long sum = 0;
		long n = 0;
		for (int y = 0; y < height; y += 4)
			for (int x = 0; x < width; x += 4) {
				sum += b.get(y * stride + x * pixel) & 0xff;
				n++;
			}
		return (int)(sum / Math.max(n, 1));
	}

	/* Opening a camera asks the desktop mode's override of the settings
	 * provider, which answers apps alone and throws for this process: the
	 * answer it caches, unset, written in before it asks. Android 16's. */
	static void no_desktop_override() {
		try {
			Class<?> flags = Class.forName("android.window.DesktopModeFlags");
			for (Field f : flags.getDeclaredFields())
				if (Modifier.isStatic(f.getModifiers()) && f.getType().getSimpleName().equals("ToggleOverride"))
					for (Object value : f.getType().getEnumConstants())
						if (value.toString().equals("OVERRIDE_UNSET")) {
							f.setAccessible(true);
							f.set(null, value);
						}
		} catch (Exception e) {
			/* An Android without the flag asks nothing. */
		}
	}

	static void camera(String id, int seconds) throws Exception {
		no_desktop_override();
		CameraManager cameras = (CameraManager)context.getSystemService(Context.CAMERA_SERVICE);
		System.out.println("cameras " + Arrays.toString(cameras.getCameraIdList()));
		if (id.equals("back") || id.equals("front")) {
			int facing = id.equals("back") ? CameraCharacteristics.LENS_FACING_BACK
			                               : CameraCharacteristics.LENS_FACING_FRONT;
			for (String one : cameras.getCameraIdList()) {
				Integer is = cameras.getCameraCharacteristics(one).get(CameraCharacteristics.LENS_FACING);
				if (is != null && is == facing) {
					id = one;
					break;
				}
			}
		}
		HandlerThread thread = new HandlerThread("camera");
		thread.start();
		final Handler handler = new Handler(thread.getLooper());
		final AtomicInteger frames = new AtomicInteger();
		final ImageReader reader = ImageReader.newInstance(640, 480, ImageFormat.YUV_420_888, 4);
		reader.setOnImageAvailableListener(r -> {
			Image image = r.acquireLatestImage();
			if (image == null)
				return;
			frames.incrementAndGet();
			Image.Plane[] p = image.getPlanes();
			last = "y " + mean(p[0].getBuffer(), p[0].getRowStride(), p[0].getPixelStride(), 640, 480) +
			       " u " + mean(p[1].getBuffer(), p[1].getRowStride(), p[1].getPixelStride(), 320, 240) +
			       " v " + mean(p[2].getBuffer(), p[2].getRowStride(), p[2].getPixelStride(), 320, 240);
			/* How often the picture turned from one colour to another. */
			int u = mean(p[1].getBuffer(), p[1].getRowStride(), p[1].getPixelStride(), 320, 240);
			if (blue >= 0 && Math.abs(u - blue) > 40)
				turns++;
			blue = u;
			image.close();
		}, handler);
		final CountDownLatch opened = new CountDownLatch(1);
		final CameraDevice[] device = new CameraDevice[1];
		cameras.openCamera(id, new CameraDevice.StateCallback() {
			public void onOpened(CameraDevice d) { device[0] = d; opened.countDown(); }
			public void onDisconnected(CameraDevice d) { System.out.println("camera disconnected"); opened.countDown(); }
			public void onError(CameraDevice d, int e) { System.out.println("camera error " + e); opened.countDown(); }
		}, handler);
		if (!opened.await(20, TimeUnit.SECONDS) || device[0] == null) {
			System.out.println("camera not opened");
			return;
		}
		final CaptureRequest.Builder request = device[0].createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
		request.addTarget(reader.getSurface());
		device[0].createCaptureSession(Arrays.asList(reader.getSurface()), new CameraCaptureSession.StateCallback() {
			public void onConfigured(CameraCaptureSession s) {
				try {
					s.setRepeatingRequest(request.build(), null, handler);
				} catch (Exception e) {
					System.out.println("camera preview not started: " + e);
				}
			}
			public void onConfigureFailed(CameraCaptureSession s) { System.out.println("camera session not configured"); }
		}, handler);
		Thread.sleep(seconds * 1000L);
		System.out.println("camera frames " + frames.get() + " turns " + turns + " last " + last);
		device[0].close();
	}
}
