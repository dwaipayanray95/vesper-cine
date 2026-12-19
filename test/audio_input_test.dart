import 'package:flutter_test/flutter_test.dart';
import 'package:vesper_cine/services/audio_input.dart';

void main() {
  const builtinBottom = AudioInput(id: 3, kind: 'builtin', name: 'Pixel 10', address: 'bottom');
  const builtinBack = AudioInput(id: 4, kind: 'builtin', name: 'Pixel 10', address: 'back');
  const usb = AudioInput(id: 41, kind: 'usb', name: 'VideoMic', address: 'card=1;device=0');

  test('automatic resolves to nothing (the phone decides)', () {
    expect(AudioInputChoice.automatic.resolve([builtinBottom, usb]), isNull);
  });

  test('a saved mic is found again after it was replugged with a new id and port', () {
    final choice = AudioInputChoice.of(usb);
    const replugged = AudioInput(id: 57, kind: 'usb', name: 'VideoMic', address: 'card=2;device=0');
    expect(choice.resolve([builtinBottom, replugged])?.id, 57);
    expect(choice.resolve([builtinBottom]), isNull); // unplugged
  });

  test('built-in mics are told apart by address', () {
    final choice = AudioInputChoice.of(builtinBack);
    expect(choice.resolve([builtinBottom, builtinBack])?.id, 4);
    expect(builtinBack.label, 'Phone microphone (back)');
    expect(usb.label, 'USB · VideoMic');
  });

  test('choice survives a JSON round trip, bad JSON is automatic', () {
    final choice = AudioInputChoice.of(usb);
    final back = AudioInputChoice.fromJson(choice.toJson());
    expect(back.matches(usb), isTrue);
    expect(AudioInputChoice.fromJson(42).isAutomatic, isTrue);
    expect(AudioInputChoice.fromJson({'kind': 3}).isAutomatic, isTrue);
  });

  test('meter scale and fall-off', () {
    expect(meterFraction(0), 1);
    expect(meterFraction(-60), 0);
    expect(meterFraction(-30), closeTo(0.5, 1e-9));
    expect(meterFraction(-120), 0);
    expect(meterFall(-10, -3, 0.1), -3); // rises at once
    expect(meterFall(-10, -40, 0.1), closeTo(-12, 1e-9)); // falls 20 dB/s
  });

  test('smoother holds the clip light 1.5 s and drops to silence without a source', () {
    final m = AudioMeterSmoother();
    var r = m.update(const AudioLevels(-1, -2, true, AudioSource.recording), 0.066, 1000);
    expect(r.clip, isTrue);
    expect(r.leftDb, -1);
    r = m.update(const AudioLevels(-30, -30, false, AudioSource.recording), 0.066, 2400);
    expect(r.clip, isTrue);
    expect(r.leftDb, closeTo(-1 - 1.32, 1e-9));
    r = m.update(const AudioLevels(-30, -30, false, AudioSource.recording), 0.066, 2600);
    expect(r.clip, isFalse);
    r = m.update(const AudioLevels(-3, -3, false, AudioSource.none), 10, 3000);
    expect(r.leftDb, -120);
    expect(r.source, AudioSource.none);
  });
}
