/*
 * phone_mic.java -- what an app that records in an emulated phone hears: a
 * WAV file, from its beginning at each recording, played round (project.md
 * section 5.4). Pushed into the phone by hull and run there by app_process
 * as the shell user for as long as the phone runs:
 *
 *	CLASSPATH=/data/local/tmp/hull-phone-mic.dex app_process / phone_mic FILE
 *
 * The file is injected by Android's own audio policy, a mix that every
 * recorder of a microphone is given in place of the sound card, so its pace
 * is Android's clock and not the emulated card's: that one stops for good
 * at the first 100 ms the host does not run the emulator. The policy's API
 * is the system's, so it is reached by reflection; the shell user holds its
 * permission, MODIFY_AUDIO_ROUTING.
 *
 * It says "ready" on its output once an app would hear the file, or
 * "failed: WHY", and exits then.
 */

import android.app.Application;
import android.content.AttributionSource;
import android.content.Context;
import android.content.ContextWrapper;
import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioRecordingConfiguration;
import android.media.AudioTrack;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Build;
import android.os.Looper;
import android.os.Process;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.List;
import java.util.concurrent.atomic.AtomicInteger;

public class phone_mic {
	/* The hidden constants of AudioMix and AudioMixingRule. */
	static final int ROUTE_FLAG_LOOP_BACK = 2;
	static final int MIX_ROLE_INJECTOR = 1;
	static final int RULE_MATCH_ATTRIBUTE_CAPTURE_PRESET = 2;
	/* Every source an app records a microphone by: DEFAULT, MIC, CAMCORDER,
	 * VOICE_RECOGNITION, VOICE_COMMUNICATION, UNPROCESSED, VOICE_PERFORMANCE. */
	static final int[] PRESETS = { 0, 1, 5, 6, 7, 9, 10 };

	/* The system's context under the caller's own name: audio's services
	 * refuse a package that is not the uid's. */
	static class shell_context extends ContextWrapper {
		shell_context(Context system) { super(system); }
		String name() { return Process.myUid() == Process.ROOT_UID ? "android" : "com.android.shell"; }
		@Override public String getPackageName() { return name(); }
		@Override public String getOpPackageName() { return name(); }
		@Override public Context getApplicationContext() { return this; }
		@Override public AttributionSource getAttributionSource() {
			return new AttributionSource.Builder(Process.myUid()).setPackageName(name()).build();
		}
	}

	/* The process's application under that name too, which is what a track
	 * says it is made by. */
	static void become(Object thread, Context context) throws Exception {
		Application self = new Application();
		Field base = ContextWrapper.class.getDeclaredField("mBase");
		Field application = thread.getClass().getDeclaredField("mInitialApplication");

		base.setAccessible(true);
		base.set(self, context);
		application.setAccessible(true);
		application.set(thread, self);
	}

	/* A WAV file's samples, 16-bit PCM, and their shape. Read as they are
	 * played, from a file that stays open though its name may go. */
	static class wav {
		final RandomAccessFile file;
		int  rate;
		int  channels;
		long start;
		long length;

		wav(String path) throws IOException {
			file = new RandomAccessFile(path, "r");
			byte[] head = new byte[12];
			byte[] chunk = new byte[8];
			file.readFully(head);
			if (!name(head, 0).equals("RIFF") || !name(head, 8).equals("WAVE"))
				throw new IOException("not a WAV file");
			while (start == 0) {
				long left = file.length() - file.getFilePointer() - 8;
				if (left < 0)
					throw new IOException("a WAV file with no samples");
				file.readFully(chunk);
				String id = name(chunk, 0);
				long size = little(chunk, 4, 4);
				if (id.equals("data")) {
					if (channels != 1 && channels != 2)
						throw new IOException("not mono or stereo");
					/* A length cut short, or never filled in, ends at the
					 * file's own end. */
					start = file.getFilePointer();
					length = Math.min(size, left);
					length -= length % (2 * channels);
					break;
				}
				if (id.equals("fmt ") && size >= 16) {
					byte[] shape = new byte[16];
					file.readFully(shape);
					if ((little(shape, 0, 2) != 1 && little(shape, 0, 2) != 0xfffe) ||
					    little(shape, 14, 2) != 16)
						throw new IOException("not 16-bit PCM");
					channels = (int)little(shape, 2, 2);
					rate = (int)little(shape, 4, 4);
					size -= 16;
				}
				file.seek(Math.min(file.length(), file.getFilePointer() + size + (size & 1)));
			}
			if (length == 0)
				throw new IOException("a WAV file with no samples");
		}

		/* The samples from `at` on into `into`, round past their end. */
		void read(long at, byte[] into) throws IOException {
			for (int got = 0; got < into.length;) {
				int n = (int)Math.min(into.length - got, length - at);
				file.seek(start + at);
				file.readFully(into, got, n);
				got += n;
				at = (at + n) % length;
			}
		}

		static String name(byte[] from, int at) throws IOException {
			return new String(from, at, 4, "US-ASCII");
		}

		static long little(byte[] from, int at, int count) {
			long value = 0;
			for (int i = count - 1; i >= 0; i--)
				value = value << 8 | (from[at + i] & 0xff);
			return value;
		}
	}

	static Method method(Class<?> of, String name) throws NoSuchMethodException {
		for (Method m : of.getMethods())
			if (m.getName().equals(name))
				return m;
		throw new NoSuchMethodException(of.getName() + "." + name);
	}

	static Object build(Object builder) throws Exception {
		return builder.getClass().getMethod("build").invoke(builder);
	}

	/* How often recording began with none running, or ended with none left. */
	static final AtomicInteger changes = new AtomicInteger();
	static volatile boolean recording;

	static AudioTrack inject(Context context, AudioManager audio, wav heard, Looper looper) throws Exception {
		Class<?> rule_class = Class.forName("android.media.audiopolicy.AudioMixingRule$Builder");
		Class<?> mix_class = Class.forName("android.media.audiopolicy.AudioMix$Builder");
		Class<?> policy_class = Class.forName("android.media.audiopolicy.AudioPolicy$Builder");

		Object rule = rule_class.getConstructor().newInstance();
		/* Android 10 has no such method, and takes the role from the rules:
		 * a capture preset is a recorder's. */
		try {
			rule_class.getMethod("setTargetMixRole", int.class).invoke(rule, MIX_ROLE_INJECTOR);
		} catch (NoSuchMethodException e) {
			if (Build.VERSION.SDK_INT >= 30)
				throw e;
		}
		for (int preset : PRESETS) {
			AudioAttributes.Builder a = new AudioAttributes.Builder();
			method(a.getClass(), "setInternalCapturePreset").invoke(a, preset);
			rule_class.getMethod("addRule", AudioAttributes.class, int.class)
			          .invoke(rule, a.build(), RULE_MATCH_ATTRIBUTE_CAPTURE_PRESET);
		}
		Object rules = build(rule);
		/* To Android 10 the mix's format is the track's that plays into it,
		 * to a later one the recorder's. */
		boolean played = Build.VERSION.SDK_INT < 30;
		int mono = played ? AudioFormat.CHANNEL_OUT_MONO : AudioFormat.CHANNEL_IN_MONO;
		int stereo = played ? AudioFormat.CHANNEL_OUT_STEREO : AudioFormat.CHANNEL_IN_STEREO;
		Object mix = mix_class.getConstructor(rules.getClass()).newInstance(rules);
		mix_class.getMethod("setFormat", AudioFormat.class).invoke(mix, new AudioFormat.Builder()
		        .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
		        .setSampleRate(heard.rate)
		        .setChannelMask(heard.channels == 2 ? stereo : mono)
		        .build());
		mix_class.getMethod("setRouteFlags", int.class).invoke(mix, ROUTE_FLAG_LOOP_BACK);
		Object mixed = build(mix);
		Object builder = policy_class.getConstructor(Context.class).newInstance(context);
		policy_class.getMethod("addMix", mixed.getClass()).invoke(builder, mixed);
		policy_class.getMethod("setLooper", Looper.class).invoke(builder, looper);
		Object policy = build(builder);
		int status = (Integer)method(AudioManager.class, "registerAudioPolicy").invoke(audio, policy);
		if (status != 0)
			throw new IOException("Android refused the audio policy, " + status);
		AudioTrack made = (AudioTrack)policy.getClass().getMethod("createAudioTrackSource", mixed.getClass())
		                                    .invoke(policy, mixed);
		if (made == null || made.getState() != AudioTrack.STATE_INITIALIZED)
			throw new IOException("Android made no track for the sound");
		/* The policy's track holds the least Android allows, and a loaded
		 * host made this process later than that every other moment: one of
		 * the same attributes, by which the policy knows it, that holds a
		 * second. */
		AudioTrack deep = new AudioTrack(made.getAudioAttributes(), made.getFormat(),
		                                 heard.rate * 2 * heard.channels, AudioTrack.MODE_STREAM,
		                                 AudioManager.AUDIO_SESSION_ID_GENERATE);
		made.release();
		if (deep.getState() != AudioTrack.STATE_INITIALIZED)
			throw new IOException("Android made no track for the sound");
		return deep;
	}

	static void play(AudioTrack track, wav heard) throws IOException {
		/* Twenty milliseconds at a time: the file's while an app records,
		 * else silence, so that the next recording has the beginning. */
		byte[] silence = new byte[heard.rate / 50 * 2 * heard.channels];
		byte[] part = new byte[silence.length];
		long at = 0;
		int seen = changes.get();

		try {
			Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO);
		} catch (SecurityException e) {
			/* As it is, then: the track's second covers it. */
		}
		track.play();
		System.out.println("ready");
		System.out.flush();
		while (true) {
			int n;
			if (seen != changes.get()) {
				seen = changes.get();
				at = 0;
				/* What still waits is of the time before: silence, or the
				 * file where the last recording left it. */
				track.pause();
				track.flush();
				track.play();
			}
			if (recording) {
				heard.read(at, part);
				n = track.write(part, 0, part.length);
				at = (at + Math.max(n, 0)) % heard.length;
			} else {
				n = track.write(silence, 0, silence.length);
			}
			if (n < 0)
				throw new IOException("Android took no more sound, " + n);
		}
	}

	public static void main(String[] args) {
		try {
			Looper.prepareMainLooper();
			Object thread = Class.forName("android.app.ActivityThread").getMethod("systemMain").invoke(null);
			Context context = new shell_context((Context)thread.getClass().getMethod("getSystemContext").invoke(thread));
			become(thread, context);
			AudioManager audio = AudioManager.class.getConstructor(Context.class).newInstance(context);
			HandlerThread events = new HandlerThread("events");
			events.start();
			audio.registerAudioRecordingCallback(new AudioManager.AudioRecordingCallback() {
				@Override public void onRecordingConfigChanged(List<AudioRecordingConfiguration> now) {
					if (recording == now.isEmpty()) {
						recording = !now.isEmpty();
						changes.incrementAndGet();
					}
				}
			}, new Handler(events.getLooper()));
			wav heard = new wav(args[0]);
			play(inject(context, audio, heard, events.getLooper()), heard);
		} catch (Throwable e) {
			Throwable why = e.getCause() != null ? e.getCause() : e;
			System.out.println("failed: " + why);
			System.exit(1);
		}
	}
}
