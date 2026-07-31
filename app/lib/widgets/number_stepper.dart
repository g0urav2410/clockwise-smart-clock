import 'dart:async';
import 'package:flutter/material.dart';
import '../theme/app_theme.dart';

/// Tap-driven +/- control for a numeric setting, in place of a Slider.
///
/// Sliders sitting inside a scrollable list get swiped by accident while the
/// user is just scrolling past them, silently changing a setting. This has
/// no such failure mode: every change is a deliberate tap, held-repeat for
/// fast adjustment, no touch/scroll ambiguity.
class NumberStepper extends StatefulWidget {
  final double value;
  final double min;
  final double max;
  final double step;
  final String Function(double) format;
  final ValueChanged<double> onChanged;
  final bool enabled;

  const NumberStepper({
    super.key,
    required this.value,
    required this.min,
    required this.max,
    required this.onChanged,
    this.step = 1,
    this.format = _defaultFormat,
    this.enabled = true,
  });

  static String _defaultFormat(double v) =>
      v == v.roundToDouble() ? v.round().toString() : v.toStringAsFixed(1);

  @override
  State<NumberStepper> createState() => _NumberStepperState();
}

class _NumberStepperState extends State<NumberStepper> {
  void _nudge(double delta) {
    if (!widget.enabled) return;
    final next = (widget.value + delta).clamp(widget.min, widget.max);
    if (next != widget.value) widget.onChanged(next);
  }

  @override
  Widget build(BuildContext context) {
    final c = Theme.of(context).extension<ClockColors>()!;
    return Row(
      children: [
        _StepButton(icon: Icons.remove, enabled: widget.enabled, onNudge: () => _nudge(-widget.step), c: c),
        Expanded(
          child: Padding(
            padding: const EdgeInsets.symmetric(horizontal: 10),
            child: Column(
              mainAxisSize: MainAxisSize.min,
              children: [
                Text(widget.format(widget.value),
                    textAlign: TextAlign.center,
                    style: TextStyle(fontSize: 13, color: c.title, fontWeight: FontWeight.w600)),
                const SizedBox(height: 4),
                ClipRRect(
                  borderRadius: BorderRadius.circular(2),
                  child: LinearProgressIndicator(
                    value: ((widget.value - widget.min) / (widget.max - widget.min)).clamp(0.0, 1.0),
                    minHeight: 3,
                    backgroundColor: c.divider,
                    valueColor: AlwaysStoppedAnimation(c.accent.withValues(alpha: widget.enabled ? 0.8 : 0.3)),
                  ),
                ),
              ],
            ),
          ),
        ),
        _StepButton(icon: Icons.add, enabled: widget.enabled, onNudge: () => _nudge(widget.step), c: c),
      ],
    );
  }
}

/// Holding the button repeats the nudge, accelerating the longer it's held --
/// a single tap-at-a-time was the actual complaint that led to this (dialing
/// in max distance across a 0.7-10.0m range one 0.1m tap at a time). Each
/// repeat re-reads the live value through onNudge (which closures over
/// widget.value at call time), so it tracks the parent's actual current
/// value on every tick rather than assuming its own start point.
class _StepButton extends StatefulWidget {
  final IconData icon;
  final bool enabled;
  final VoidCallback onNudge;
  final ClockColors c;
  const _StepButton({required this.icon, required this.enabled, required this.onNudge, required this.c});

  @override
  State<_StepButton> createState() => _StepButtonState();
}

class _StepButtonState extends State<_StepButton> {
  Timer? _repeat;
  int _ticks = 0;

  void _start() {
    if (!widget.enabled) return;
    widget.onNudge();   // immediate first step, no delay
    _ticks = 0;
    _repeat?.cancel();
    // Waits one interval before the first repeat (so a quick tap-release
    // never double-fires), then speeds up: slow enough to place the last
    // couple of steps precisely, fast enough that crossing a wide range
    // doesn't mean dozens of taps.
    _repeat = Timer.periodic(const Duration(milliseconds: 350), (_) {
      _ticks++;
      if (_ticks == 3) _restartFaster(const Duration(milliseconds: 120));
      if (_ticks == 10) _restartFaster(const Duration(milliseconds: 40));
      widget.onNudge();
    });
  }

  void _restartFaster(Duration interval) {
    _repeat?.cancel();
    _repeat = Timer.periodic(interval, (_) => widget.onNudge());
  }

  void _stop() {
    _repeat?.cancel();
    _repeat = null;
  }

  @override
  void dispose() {
    _repeat?.cancel();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    return GestureDetector(
      onTapDown: (_) => _start(),
      onTapUp: (_) => _stop(),
      onTapCancel: _stop,
      child: Material(
        color: widget.c.divider.withValues(alpha: 0.6),
        shape: const CircleBorder(),
        child: Padding(
          padding: const EdgeInsets.all(8),
          child: Icon(widget.icon, size: 18, color: widget.enabled ? widget.c.title : widget.c.muted),
        ),
      ),
    );
  }
}
