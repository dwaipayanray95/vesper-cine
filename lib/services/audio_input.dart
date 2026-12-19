/// Microphones and level meters (0.30.0). Pure logic, tested in test/audio_input_test.dart.
library;

/// Where the levels come from: nothing, the preview level monitor, or the take being recorded.
enum AudioSource { none, monitor, recording }

class AudioLevels {
  final double leftDb;
  final double rightDb;
  final bool clipped;
  final AudioSource source;
  const AudioLevels(this.leftDb, this.rightDb, this.clipped, this.source);
}

/// A microphone Android offers. `id` changes when a device is plugged in again,
/// so the saved choice is matched by kind + name + address ([AudioInputChoice]).
class AudioInput {
  final int id;
  final String kind; // builtin, wired, usb, bluetooth
  final String name;
  final String address;
  final int channels;
  const AudioInput({required this.id, required this.kind, required this.name, this.address = '', this.channels = 0});

  bool get bluetooth => kind == 'bluetooth';

  /// What the settings list shows, e.g. "USB · RØDE VideoMic GO II".
  String get label {
    switch (kind) {
      case 'builtin':
        final where = switch (address.toLowerCase()) {
          'bottom' => 'bottom',
          'back' => 'back',
          'top' => 'top',
          '' => '',
          _ => address,
        };
        return where.isEmpty ? 'Phone microphone' : 'Phone microphone ($where)';
      case 'wired':
        return 'Wired · ${name.isEmpty ? 'headset / line in' : name}';
      case 'usb':
        return 'USB · ${name.isEmpty ? 'microphone' : name}';
      case 'bluetooth':
        return 'Bluetooth · ${name.isEmpty ? 'headset' : name}';
    }
    return name.isEmpty ? kind : name;
  }

  String get note => switch (kind) {
    'bluetooth' => 'Phone-call quality (usually 16 kHz mono) and a little delay. Use a USB or wired mic for real sound.',
    'usb' => 'Recorded at 48 kHz stereo, 320 kb/s AAC.',
    'wired' => 'Recorded at 48 kHz stereo, 320 kb/s AAC.',
    _ => 'The phone picks its microphones for video (stereo when it can).',
  };
}

/// The saved microphone choice. `kind` empty = automatic (the phone's choice:
/// an external mic when one is plugged in, otherwise the built-in ones).
class AudioInputChoice {
  final String kind;
  final String name;
  final String address;
  const AudioInputChoice({this.kind = '', this.name = '', this.address = ''});
  static const automatic = AudioInputChoice();

  bool get isAutomatic => kind.isEmpty;

  factory AudioInputChoice.of(AudioInput d) => AudioInputChoice(kind: d.kind, name: d.name, address: d.address);

  Map<String, String> toJson() => {'kind': kind, 'name': name, 'address': address};

  factory AudioInputChoice.fromJson(Object? j) {
    if (j is! Map) return automatic;
    String s(String k) => j[k] is String ? j[k] as String : '';
    return AudioInputChoice(kind: s('kind'), name: s('name'), address: s('address'));
  }

  /// The device this choice means right now, or null (automatic, or the mic is unplugged).
  AudioInput? resolve(List<AudioInput> devices) {
    if (isAutomatic) return null;
    for (final d in devices) {
      if (d.kind == kind && d.name == name && d.address == address) return d;
    }
    // Same kind and name on another port / address (e.g. a USB mic replugged).
    for (final d in devices) {
      if (d.kind == kind && d.name == name) return d;
    }
    return null;
  }

  bool matches(AudioInput d) => d.kind == kind && d.name == name && d.address == address;
}

/// Meter scale: -60 dBFS (empty) .. 0 dBFS (full), linear in dB.
double meterFraction(double db) => ((db + 60) / 60).clamp(0.0, 1.0);

/// Peak hold for a meter bar: rises at once, falls ~20 dB per second.
double meterFall(double shown, double peakDb, double dtSeconds) {
  final fallen = shown - 20 * dtSeconds;
  return peakDb > fallen ? peakDb : (fallen < -120 ? -120 : fallen);
}

/// What a meter shows: smoothed peaks (dBFS), a clip light held for 1.5 s, and the source.
class AudioMeterReading {
  final double leftDb;
  final double rightDb;
  final bool clip;
  final AudioSource source;
  const AudioMeterReading(this.leftDb, this.rightDb, this.clip, this.source);
}

/// Turns the raw peaks polled from the engine into what the meter bars show.
class AudioMeterSmoother {
  double _l = -120, _r = -120;
  int _clipUntilMs = 0;

  AudioMeterReading update(AudioLevels lv, double dtSeconds, int nowMs) {
    final live = lv.source != AudioSource.none;
    _l = meterFall(_l, live ? lv.leftDb : -120, dtSeconds);
    _r = meterFall(_r, live ? lv.rightDb : -120, dtSeconds);
    if (lv.clipped) _clipUntilMs = nowMs + 1500;
    return AudioMeterReading(_l, _r, nowMs < _clipUntilMs, lv.source);
  }
}
