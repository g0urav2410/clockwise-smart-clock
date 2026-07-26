import 'package:flutter/material.dart';

/// The Clockwise mark: a seven-segment "C" with the display's colon beside it.
///
/// The same shape as the launcher icon (`tools/gen_icon.py`), drawn rather than
/// shipped as an image so it stays crisp at any size and takes its colour from
/// the theme instead of being baked in — the app bar sits on a light surface in
/// light mode and a dark one in dark mode, and a fixed cyan would only work on
/// one of them.
class ClockwiseMark extends StatelessWidget {
  const ClockwiseMark({super.key, required this.size, this.color, this.dotColor});

  final double size;

  /// Defaults to the theme's accent colour.
  final Color? color;

  /// The colon. Defaults to [color] at reduced opacity, which keeps it legible
  /// on either theme without needing a second brand colour that might clash.
  final Color? dotColor;

  @override
  Widget build(BuildContext context) {
    final base = color ?? Theme.of(context).colorScheme.primary;
    return CustomPaint(
      size: Size(size, size),
      painter: _MarkPainter(base, dotColor ?? base.withValues(alpha: 0.55)),
    );
  }
}

class _MarkPainter extends CustomPainter {
  _MarkPainter(this.color, this.dotColor);

  final Color color;
  final Color dotColor;

  // Design-space geometry, identical to tools/gen_icon.py. The mark occupies
  // x 58..158, y 40..152 on a 192-unit canvas; _fit below maps that box into
  // whatever size the widget is given.
  static const _segments = <List<double>>[
    [72, 40, 60, 16],    // top
    [58, 50, 16, 42],    // upper left
    [58, 100, 16, 42],   // lower left
    [72, 136, 60, 16],   // bottom
  ];
  static const _dots = <List<double>>[
    [150, 66],
    [150, 126],
  ];
  static const _bx = 58.0, _by = 40.0, _bw = 100.0, _bh = 112.0;

  @override
  void paint(Canvas canvas, Size size) {
    // Preserve the aspect ratio and centre within the given box.
    final k = (size.width / _bw).clamp(0.0, size.height / _bh);
    final ox = (size.width - _bw * k) / 2 - _bx * k;
    final oy = (size.height - _bh * k) / 2 - _by * k;

    double x(double v) => ox + v * k;
    double y(double v) => oy + v * k;

    final seg = Paint()..color = color..isAntiAlias = true;
    for (final s in _segments) {
      canvas.drawRRect(
        RRect.fromRectAndRadius(
          Rect.fromLTWH(x(s[0]), y(s[1]), s[2] * k, s[3] * k),
          Radius.circular(6 * k),
        ),
        seg,
      );
    }

    final dot = Paint()..color = dotColor..isAntiAlias = true;
    for (final d in _dots) {
      canvas.drawCircle(Offset(x(d[0]), y(d[1])), 8 * k, dot);
    }
  }

  @override
  bool shouldRepaint(_MarkPainter old) =>
      old.color != color || old.dotColor != dotColor;
}
