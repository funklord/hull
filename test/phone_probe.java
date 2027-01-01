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
 *	ble NAME [pair|bond]  Bluetooth LE, run as `shell`: the device of that
 *	                      name scanned for, connected, its first readable
 *	                      characteristic read and a writable one written,
 *	                      paired with if asked and read again, and let go,
 *	                      the pairing forgotten but for `bond`
 *	serve NAME SECONDS    an advertiser of that name with one characteristic
 *	                      to read and one to write
 *
 * Each says what it found on one line a thing, for a test to grep. Every
 * wait is bounded; the program exits when done.
 */

import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattServer;
import android.bluetooth.BluetoothGattServerCallback;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothManager;
import android.bluetooth.le.AdvertiseCallback;
import android.bluetooth.le.AdvertiseData;
import android.bluetooth.le.AdvertiseSettings;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanResult;
import android.bluetooth.le.ScanSettings;
import android.content.AttributionSource;
import android.content.Context;
import android.content.ContextWrapper;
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

	public static void main(final String[] args) throws Exception {
		/* The system's context, as system_server has it: what MediaDrm
		 * names as its package, and what the managers are had from. */
		Looper.prepareMainLooper();
		Object thread = Class.forName("android.app.ActivityThread").getMethod("systemMain").invoke(null);
		context = (Context)thread.getClass().getMethod("getSystemContext").invoke(thread);
		/* Bluetooth's words come on the main thread, which so is free. */
		if (args.length > 0 && (args[0].equals("ble") || args[0].equals("serve"))) {
			new Thread() {
				@Override public void run() {
					try {
						if (args[0].equals("ble") && args.length >= 2)
							ble(args[1], args.length > 2, args.length > 2 && args[2].equals("bond"));
						else if (args[0].equals("serve") && args.length == 3)
							serve(args[1], Integer.parseInt(args[2]));
					} catch (Exception e) {
						e.printStackTrace(System.out);
					}
					System.exit(0);
				}
			}.start();
			Looper.loop();
		}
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
			System.out.println("usage: phone_probe drm | record SECONDS FILE | sensor TYPE... | camera ID SECONDS"
				+ " | ble NAME [pair|bond] | serve NAME SECONDS");
		System.exit(0);
	}

	/* What the callbacks below were told, one word each, in order. */
	static final java.util.concurrent.LinkedBlockingQueue<String> told =
		new java.util.concurrent.LinkedBlockingQueue<>();

	/* The next word beginning with one of `wanted`, or null after 30 s. */
	static String next(String wanted) throws InterruptedException {
		long end = System.currentTimeMillis() + 30000;
		for (;;) {
			String word = told.poll(Math.max(1, end - System.currentTimeMillis()), TimeUnit.MILLISECONDS);
			if (word == null)
				return null;
			if (word.startsWith(wanted) || word.startsWith("lost"))
				return word;
		}
	}

	static String text(byte[] value) {
		return value == null ? "nothing" : new String(value, java.nio.charset.StandardCharsets.UTF_8);
	}

	/* Bluetooth holds who asks to the package they say: adb's shell is one,
	 * with an app's own permissions for it. */
	static BluetoothManager bluetooth() throws Exception {
		/* As an app's start does, for the libraries that come as modules. */
		java.lang.reflect.Method modules = Class.forName("android.app.ActivityThread").getDeclaredMethod("initializeMainlineModules");
		modules.setAccessible(true);
		modules.invoke(null);
		context = new ContextWrapper(context) {
			@Override public String getPackageName() {
				return "com.android.shell";
			}
			@Override public String getOpPackageName() {
				return "com.android.shell";
			}
			@Override public Context getApplicationContext() {
				return this;
			}
			@Override public AttributionSource getAttributionSource() {
				return new AttributionSource.Builder(android.os.Process.myUid()).setPackageName("com.android.shell").build();
			}
		};
		java.lang.reflect.Constructor<BluetoothManager> made = BluetoothManager.class.getDeclaredConstructor(Context.class);
		made.setAccessible(true);
		BluetoothManager manager = made.newInstance(context);
		/* The manager asks the process's first context who it is: "android". */
		AttributionSource shell = context.getAttributionSource();
		java.lang.reflect.Method adapter = BluetoothAdapter.class.getDeclaredMethod("createAdapter", AttributionSource.class);
		adapter.setAccessible(true);
		for (Field f : BluetoothManager.class.getDeclaredFields()) {
			f.setAccessible(true);
			if (f.getType() == AttributionSource.class)
				f.set(manager, shell);
			else if (f.getType() == BluetoothAdapter.class)
				f.set(manager, adapter.invoke(null, shell));
		}
		return manager;
	}

	static void ble(final String name, boolean pair, boolean keep) throws Exception {
		BluetoothAdapter adapter = bluetooth().getAdapter();
		System.out.println("bluetooth " + (adapter.isEnabled() ? "on" : "off") + ", " + adapter.getAddress());
		final BluetoothDevice[] found = new BluetoothDevice[1];
		ScanCallback heard = new ScanCallback() {
			@Override public void onScanResult(int type, ScanResult result) {
				String called = result.getScanRecord() == null ? null : result.getScanRecord().getDeviceName();
				if (name.equals(called) && found[0] == null) {
					found[0] = result.getDevice();
					told.add("found " + called + " " + result.getDevice().getAddress() + " at " + result.getRssi() + " dBm");
				}
			}
			@Override public void onScanFailed(int code) {
				told.add("found nothing: scan failed " + code);
			}
		};
		BluetoothLeScanner scanner = adapter.getBluetoothLeScanner();
		scanner.startScan(null, new ScanSettings.Builder().setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY).build(), heard);
		System.out.println(next("found"));
		scanner.stopScan(heard);
		if (found[0] == null)
			return;
		BluetoothGatt gatt = found[0].connectGatt(context, false, new BluetoothGattCallback() {
			@Override public void onConnectionStateChange(BluetoothGatt g, int status, int state) {
				told.add(state == BluetoothGatt.STATE_CONNECTED ? "connected " + status : "lost " + status);
			}
			@Override public void onServicesDiscovered(BluetoothGatt g, int status) {
				told.add("services " + status + " " + g.getServices().size());
			}
			@Override public void onCharacteristicRead(BluetoothGatt g, BluetoothGattCharacteristic c, byte[] value, int status) {
				told.add("read " + status + " " + text(value));
			}
			@Override public void onCharacteristicWrite(BluetoothGatt g, BluetoothGattCharacteristic c, int status) {
				told.add("written " + status);
			}
		}, BluetoothDevice.TRANSPORT_LE);
		System.out.println(next("connected"));
		gatt.discoverServices();
		System.out.println(next("services"));
		BluetoothGattCharacteristic readable = null;
		BluetoothGattCharacteristic writable = null;
		for (BluetoothGattService service : gatt.getServices())
			if (!service.getUuid().toString().startsWith("00001800") && !service.getUuid().toString().startsWith("00001801"))
				for (BluetoothGattCharacteristic c : service.getCharacteristics()) {
					if ((c.getProperties() & BluetoothGattCharacteristic.PROPERTY_READ) != 0 && readable == null)
						readable = c;
					if ((c.getProperties() & BluetoothGattCharacteristic.PROPERTY_WRITE) != 0 && writable == null)
						writable = c;
				}
		if (readable != null) {
			gatt.readCharacteristic(readable);
			System.out.println(next("read"));
		}
		if (writable != null) {
			gatt.writeCharacteristic(writable, "from the phone".getBytes(), BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
			System.out.println(next("written"));
		}
		if (pair) {
			found[0].createBond();
			/* The question Settings would put to a person, answered yes. */
			for (int i = 0; i < 100 && found[0].getBondState() != BluetoothDevice.BOND_BONDED; i++) {
				Thread.sleep(200);
				try {
					BluetoothDevice.class.getMethod("setPairingConfirmation", boolean.class).invoke(found[0], true);
				} catch (ReflectiveOperationException e) {
					System.out.println("confirming: " + e);
					break;
				}
			}
			System.out.println(found[0].getBondState() == BluetoothDevice.BOND_BONDED ? "paired" : "not paired");
			if (readable != null) {
				gatt.readCharacteristic(readable);
				System.out.println("after it, " + next("read"));
			}
		}
		gatt.disconnect();
		System.out.println(next("lost"));
		/* A board keeps no bond unless told to, and Android hangs up on a
		 * device it has one with that does not. */
		if (pair && !keep)
			BluetoothDevice.class.getMethod("removeBond").invoke(found[0]);
		gatt.close();
	}

	static void serve(String name, int seconds) throws Exception {
		BluetoothManager manager = bluetooth();
		BluetoothAdapter adapter = manager.getAdapter();
		final BluetoothGattServer[] server = new BluetoothGattServer[1];
		server[0] = manager.openGattServer(context, new BluetoothGattServerCallback() {
			@Override public void onConnectionStateChange(BluetoothDevice d, int status, int state) {
				System.out.println((state == BluetoothGatt.STATE_CONNECTED ? "connected by " : "left by ") + d.getAddress());
			}
			@Override public void onServiceAdded(int status, BluetoothGattService s) {
				told.add("service " + status);
			}
			@Override public void onCharacteristicReadRequest(BluetoothDevice d, int id, int offset, BluetoothGattCharacteristic c) {
				byte[] value = "hello from the phone".getBytes();
				System.out.println("was read");
				server[0].sendResponse(d, id, BluetoothGatt.GATT_SUCCESS, offset,
				                       Arrays.copyOfRange(value, Math.min(offset, value.length), value.length));
			}
			@Override public void onCharacteristicWriteRequest(BluetoothDevice d, int id, BluetoothGattCharacteristic c,
			                                                   boolean prepared, boolean answer, int offset, byte[] value) {
				System.out.println("was told " + text(value));
				if (answer)
					server[0].sendResponse(d, id, BluetoothGatt.GATT_SUCCESS, offset, value);
			}
		});
		BluetoothGattService service = new BluetoothGattService(UUID.fromString("0000180f-0000-1000-8000-00805f9b34fb"),
		                                                        BluetoothGattService.SERVICE_TYPE_PRIMARY);
		service.addCharacteristic(new BluetoothGattCharacteristic(UUID.fromString("00002a19-0000-1000-8000-00805f9b34fb"),
			BluetoothGattCharacteristic.PROPERTY_READ, BluetoothGattCharacteristic.PERMISSION_READ));
		service.addCharacteristic(new BluetoothGattCharacteristic(UUID.fromString("00002a1a-0000-1000-8000-00805f9b34fb"),
			BluetoothGattCharacteristic.PROPERTY_WRITE, BluetoothGattCharacteristic.PERMISSION_WRITE));
		server[0].addService(service);
		System.out.println(next("service"));
		adapter.setName(name);
		Thread.sleep(1000);
		adapter.getBluetoothLeAdvertiser().startAdvertising(
			new AdvertiseSettings.Builder().setConnectable(true).setAdvertiseMode(AdvertiseSettings.ADVERTISE_MODE_LOW_LATENCY).build(),
			new AdvertiseData.Builder().setIncludeDeviceName(true).build(), new AdvertiseCallback() {
				@Override public void onStartSuccess(AdvertiseSettings s) {
					told.add("advertising");
				}
				@Override public void onStartFailure(int code) {
					told.add("advertising failed " + code);
				}
			});
		System.out.println(next("advertising"));
		Thread.sleep(seconds * 1000L);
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
