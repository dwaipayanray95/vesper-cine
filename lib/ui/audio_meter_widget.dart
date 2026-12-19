import 'package:flutter/foundation.dart';
import 'package:flutter/material.dart';

import '../services/audio_input.dart';

/// Two-channel peak meter (L / R), -60..0 dBFS: green up to -12, amber to -6,
/// red above; ticks at -24, -12 and -6 dB; "CLIP" lights for 1.5 s after a clip.
class AudioMeterBars extends StatelessWidget {
  final ValueListenable<AudioMeterReading?> levels;
  final bool horizontal;
  const AudioMeterBars({super.key, required this.levels, this.horizontal = false});

  @override
  Widget build(BuildContext context) {
    return ValueListenableBuilder<AudioMeterReading?>(
      valueListenable: levels,
      builder: (context, r, _) {
        final live = r != null && r.source != AudioSource.none;
        final label = !live
            ? 'MIC'
            : r.clip
            ? 'CLIP'
            : r.source == AudioSource.recording
            ? 'REC'
            : 'LVL';
        final labelColor = !live ? Colors.white30 : (r.clip ? Colors.redAccent : Colors.white60);
        final bars = CustomPaint(
          painter: _MeterPainter(live ? r.leftDb : -120, live ? r.rightDb : -120, horizontal, live),
        );
        final text = Text(
          label,
          style: TextStyle(color: labelColor, fontSize: 9, fontFamily: 'monospace', fontWeight: FontWeight.bold),
        );
        return Container(
          padding: const EdgeInsets.all(5),
          decoration: BoxDecoration(color: const Color(0x990D0E12), borderRadius: BorderRadius.circular(6)),
          child: horizontal
              ? Row(children: [text, const SizedBox(width: 6), Expanded(child: bars)])
              : Column(children: [Expanded(child: bars), const SizedBox(height: 3), text]),
        );
      },
    );
  }
}

class _MeterPainter extends CustomPainter {
  final double l, r;
  final bool horizontal, live;
  _MeterPainter(this.l, this.r, this.horizontal, this.live);

  static Color _zone(double db) => db > -6 ? Colors.redAccent : (db > -12 ? Colors.amber : Colors.greenAccent);

  @override
  void paint(Canvas canvas, Size size) {
    final len = horizontal ? size.width : size.height;
    final thick = horizontal ? size.height : size.width;
    const gap = 3.0;
    final barThick = (thick - gap) / 2;
    final bg = Paint()..color = Colors.white10;
    for (var ch = 0; ch < 2; ch++) {
      final db = ch == 0 ? l : r;
      final off = ch * (barThick + gap);
      Rect full = horizontal ? Rect.fromLTWH(0, off, len, barThick) : Rect.fromLTWH(off, 0, barThick, len);
      canvas.drawRect(full, bg);
      if (!live) continue;
      // Drawn in three zones so the colour shows where the peak reached.
      for (final (lo, hi) in const [(-60.0, -12.0), (-12.0, -6.0), (-6.0, 0.0)]) {
        if (db <= lo) break;
        final a = meterFraction(lo) * len;
        final b = meterFraction(db < hi ? db : hi) * len;
        final p = Paint()..color = _zone((lo + hi) / 2);
        canvas.drawRect(
          horizontal ? Rect.fromLTWH(a, off, b - a, barThick) : Rect.fromLTWH(off, len - b, barThick, b - a),
          p,
        );
      }
    }
    final tick = Paint()
      ..color = Colors.white38
      ..strokeWidth = 1;
    for (final db in const [-24.0, -12.0, -6.0]) {
      final t = meterFraction(db) * len;
      if (horizontal) {
        canvas.drawLine(Offset(t, 0), Offset(t, thick), tick);
      } else {
        canvas.drawLine(Offset(0, len - t), Offset(thick, len - t), tick);
      }
    }
  }

  @override
  bool shouldRepaint(_MeterPainter old) => old.l != l || old.r != r || old.live != live || old.horizontal != horizontal;
}
