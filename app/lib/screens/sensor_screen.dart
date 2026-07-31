import 'dart:async';
import 'package:flutter/material.dart';
import 'package:shared_preferences/shared_preferences.dart';
import 'package:provider/provider.dart';
import '../services/clock_api.dart';
import '../services/clock_controller.dart';
import '../theme/app_theme.dart';
import '../widgets/clock_card.dart';
import '../widgets/number_stepper.dart';
import 'home_screen.dart' show showToast;

/// The LD2402 splits range into fixed ~0.7m "gates". Gate 0 is nearest; each
/// higher gate is one slice further out. Used to label everything by real
/// distance instead of a bare gate number.
///
/// 16 gates * 0.7m = 11.2m in theory, but the datasheet caps supported range
/// at 10.0m (matching setMaxDistanceMeters' own 0.7-10.0m clamp in the
/// firmware) -- gate 15 is entirely past that, and gate 14 straddles it. Clip
/// the printed range to the real spec instead of the raw arithmetic, so the
/// UI doesn't claim range the sensor isn't actually rated for.
const double _gateWidthM = 0.7;
const double _sensorMaxRangeM = 10.0;
String _gateRange(int gate) {
  final lo = gate * _gateWidthM;
  if (lo >= _sensorMaxRangeM) return 'beyond ${_sensorMaxRangeM.toStringAsFixed(1)}m range';
  final hi = ((gate + 1) * _gateWidthM).clamp(0, _sensorMaxRangeM);
  return '${lo.toStringAsFixed(1)}–${hi.toStringAsFixed(1)} m';
}

/// HLK-LD2402 presence radar -- live readings, calibration, and thresholds.
/// A separate section rather than folded into Advanced: this talks to a
/// different device on the clock's UART, not the clock's own settings, and
/// the config fetch is slow (~35 small serial round-trips), so it only
/// happens when this page is actually opened.
class SensorScreen extends StatefulWidget {
  const SensorScreen({super.key});
  @override
  State<SensorScreen> createState() => _SensorScreenState();
}

class _SensorScreenState extends State<SensorScreen> {
  Timer? _poll;
  SensorState? _live;
  // Every other card on this screen surfaces its errors; this poll used to
  // swallow all of them silently, which meant "the Live card just never
  // shows anything" had no diagnosable cause anywhere in the UI.
  String? _liveError;
  int _liveFailures = 0;
  SensorConfig? _cfg;
  bool _cfgLoading = false;
  String? _cfgError;
  // Distinct from _cfgError: the clock answered 409 "sensor busy", so this is
  // a wait, not a failure. Drives a calm message and a retry loop.
  bool _cfgBusy = false;
  // Distinct from both: the live-state poll already knows the sensor isn't
  // wired at all, so a config-mode 409 here isn't "busy, try again shortly"
  // -- it's just going to keep timing out. Without this, _cfgBusy's 2s retry
  // loop kept firing anyway, which flipped _LiveCard between "Not detected"
  // and "Busy — sensor paused" every couple of seconds with nothing plugged
  // in. One calm state instead, that clears itself the moment _live reports
  // connected again.
  bool _cfgNotConnected = false;
  // Paused while calibration/auto-gain is running -- both hold the sensor's
  // UART for many seconds, and the ESP8266 web server only handles one
  // request at a time, so once-a-second polling underneath a 20s+ blocking
  // request just piles up pending connections against a very memory-limited
  // device instead of doing anything useful.
  bool _sensorBusy = false;

  ClockApi? _api(BuildContext context) {
    final ctl = context.read<ClockController>();
    if (!ctl.hasDevice) return null;
    return ClockApi(ctl.current!.host, pin: ctl.current!.pin);
  }

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addPostFrameCallback((_) {
      _pollLive();
      _loadConfig();
      _loadPollRate();
      // Default 300ms: the sensor's own datasheet gives its internal refresh
      // cycle as ~165ms, so that's the real ceiling on how often new data can
      // even exist -- 300ms is close to that without over-polling, and the
      // GET here is cheap (reads state the radar driver already parsed in the
      // background, no UART round-trip per request). Adjustable below, because
      // fast polling makes the readings visibly restless when you just want to
      // watch them, and costs battery and WiFi for no benefit when idle.
      _restartPolling();
    });
  }

  @override
  void dispose() {
    _poll?.cancel();
    super.dispose();
  }

  static const _kPollKey = 'sensorPollMs';
  int _pollMs = 300;

  Future<void> _loadPollRate() async {
    final p = await SharedPreferences.getInstance();
    final v = p.getInt(_kPollKey);
    if (v != null && mounted && v != _pollMs) setState(() => _pollMs = v);
    _restartPolling();
  }

  Future<void> _setPollRate(int ms) async {
    setState(() => _pollMs = ms);
    _restartPolling();
    (await SharedPreferences.getInstance()).setInt(_kPollKey, ms);
  }

  void _restartPolling() {
    _poll?.cancel();
    _poll = Timer.periodic(Duration(milliseconds: _pollMs), (_) => _pollLive());
  }

  Future<void> _pollLive() async {
    if (_sensorBusy) return;
    final api = _api(context);
    if (api == null) return;
    try {
      final s = await api.sensorState();
      final wasConnected = _live?.connected ?? true;
      _liveFailures = 0;
      if (mounted) setState(() { _live = s; _liveError = null; });
      // Sensor just came online -- the settings read we gave up on earlier
      // is worth retrying now instead of waiting for a manual Retry tap.
      if (s.connected && !wasConnected && _cfgNotConnected) _loadConfig();
    } catch (e) {
      // Every other card on this screen surfaces its errors -- this one used
      // to swallow them, silently. Only actually show it once a few in a row
      // have failed, so one dropped packet on a 300ms poll doesn't flash a
      // banner; a genuinely broken poll will keep failing regardless.
      _liveFailures++;
      if (_liveFailures >= 3 && mounted) setState(() => _liveError = '$e');
    }
  }

  // quiet: this is the busy-retry calling itself, so leave the "Sensor busy"
  // card exactly as it is. Flipping back to the loading spinner on every retry
  // made the card swap busy -> spinner -> busy every two seconds, which reads
  // as the screen flashing.
  Future<void> _loadConfig({bool quiet = false}) async {
    final api = _api(context);
    if (api == null) return;
    if (!quiet) {
      setState(() { _cfgLoading = true; _cfgError = null; _cfgBusy = false; _cfgNotConnected = false; });
    }
    try {
      final c = await api.sensorConfig();
      if (mounted) setState(() { _cfg = c; _cfgLoading = false; _cfgBusy = false; _cfgNotConnected = false; });
    } on ClockBusyException {
      if (!mounted) return;
      // The live-state poll already knows there's no sensor wired -- this
      // 409 is just that same fact surfacing from a different endpoint, not
      // a transient "mid-exchange, try again" state. Don't feed the retry
      // loop; _pollLive() will kick a fresh load once it sees connected again.
      if (_live?.connected == false) {
        setState(() { _cfgNotConnected = true; _cfgBusy = false; _cfgLoading = false; _cfgError = null; });
        return;
      }
      // Genuinely mid-exchange: the clock is talking to the sensor for a
      // calibration run (holds it for up to two minutes). Say so plainly and
      // keep trying, rather than showing a red error for something that will
      // fix itself. Reopening this screen mid-calibration used to land here
      // and report "could not load sensor settings", which read as the
      // sensor having gone missing.
      setState(() { _cfgBusy = true; _cfgLoading = false; _cfgError = null; });
      await Future.delayed(const Duration(seconds: 2));
      if (mounted && _cfgBusy) _loadConfig(quiet: true);
    } catch (e) {
      if (mounted) setState(() { _cfgError = '$e'; _cfgLoading = false; });
    }
  }

  @override
  Widget build(BuildContext context) {
    final ctl = context.watch<ClockController>();
    final c = Theme.of(context).extension<ClockColors>()!;

    if (!ctl.hasDevice) {
      return Scaffold(
        appBar: AppBar(title: const Text('Presence sensor')),
        body: Center(child: Text('No clock added', style: TextStyle(color: c.muted))),
      );
    }

    return Scaffold(
      appBar: AppBar(title: const Text('Presence sensor')),
      body: ListView(
        padding: const EdgeInsets.all(14),
        children: [
          _SectionHeader('Live'),
          _LiveCard(
            live: _live,
            error: _liveError,
            busy: _sensorBusy || _cfgBusy,
            pollMs: _pollMs,
            onPollMs: _setPollRate,
          ),
          _SectionHeader('Behavior'),
          _DimOverlayCard(dimActive: ctl.state?.presenceDimActive, ctl: ctl),
          _SectionHeader('Range & timing'),
          if (_cfgLoading)
            const GlassCard(
              child: Padding(
                padding: EdgeInsets.symmetric(vertical: 8),
                child: Center(child: CircularProgressIndicator()),
              ),
            )
          else if (_cfgBusy)
            GlassCard(
              child: Row(children: [
                const SizedBox(
                  width: 16, height: 16,
                  child: CircularProgressIndicator(strokeWidth: 2),
                ),
                const SizedBox(width: 10),
                Expanded(
                  child: Text(
                    'Sensor busy — settings will load when it\'s free.',
                    style: TextStyle(fontSize: 12, color: c.muted),
                  ),
                ),
              ]),
            )
          else if (_cfgNotConnected)
            GlassCard(
              child: Row(children: [
                Icon(Icons.sensors_off, size: 16, color: c.muted),
                const SizedBox(width: 10),
                Expanded(
                  child: Text(
                    'Sensor not connected — settings will load once it\'s wired up.',
                    style: TextStyle(fontSize: 12, color: c.muted),
                  ),
                ),
              ]),
            )
          else if (_cfgError != null)
            GlassCard(
              child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
                Text('Could not load sensor settings', style: TextStyle(color: c.title)),
                const SizedBox(height: 4),
                Text(_cfgError!, style: TextStyle(fontSize: 11, color: c.muted)),
                const SizedBox(height: 8),
                FilledButton(onPressed: _loadConfig, child: const Text('Retry')),
              ]),
            )
          else if (_cfg != null)
            _ConfigCard(
              cfg: _cfg!,
              onSaved: () async {
                await _loadConfig();
                if (mounted) showToast(context, 'Applied');
              },
              apiOf: () => _api(context),
              busy: _sensorBusy,
            ),
          _SectionHeader('Calibration'),
          // Deliberately NOT gated on _cfg, unlike the cards around it. This
          // card needs nothing from the settings read, and it owns the
          // "resume a calibration already in progress" check -- which only
          // runs when the card is built. Hiding it whenever settings failed
          // meant that reopening this screen mid-calibration, the one moment
          // the settings read is guaranteed to be refused, was exactly when
          // resume could never happen.
          _CalibrationCard(
            apiOf: () => _api(context),
            onBusyChanged: (busy) => setState(() => _sensorBusy = busy),
          ),
          _SectionHeader('Per-gate tuning'),
          if (_cfg != null)
            _GateTuningCard(
              apiOf: () => _api(context),
              liveOf: () => _live,
              engineering: _cfg!.engineering,
              onEngineeringChanged: () => _loadConfig(),
              maxDistanceM: _cfg!.maxDistanceM,
              busy: _sensorBusy,
            ),
          if (ctl.info?.isC3 != true) ...[
            _SectionHeader('Diagnostics'),
            _SerialDebugCard(ctl: ctl),
          ],
        ],
      ),
    );
  }
}

class _SectionHeader extends StatelessWidget {
  final String title;
  const _SectionHeader(this.title);
  @override
  Widget build(BuildContext context) {
    final c = Theme.of(context).extension<ClockColors>()!;
    return Padding(
      padding: const EdgeInsets.fromLTRB(4, 10, 4, 6),
      child: Text(
        title.toUpperCase(),
        style: TextStyle(
          fontSize: 11,
          fontWeight: FontWeight.w600,
          letterSpacing: 0.8,
          color: c.muted,
        ),
      ),
    );
  }
}

class _LiveCard extends StatelessWidget {
  final SensorState? live;
  final String? error;
  // The sensor stops its normal stream while it's in config mode, so
  // connected() reads false for the whole of a calibration run even though it
  // is very much alive and talking. Reporting "Not detected" there looked like
  // the sensor had been unplugged at the worst possible moment.
  final bool busy;
  final int pollMs;
  final ValueChanged<int> onPollMs;
  const _LiveCard({required this.live, this.error, this.busy = false,
      required this.pollMs, required this.onPollMs});

  @override
  Widget build(BuildContext context) {
    final c = Theme.of(context).extension<ClockColors>()!;
    final l = live;
    return GlassCard(
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Row(children: [
            Text('Live', style: TextStyle(fontSize: 14, color: c.title)),
            const Spacer(),
            Icon(Icons.circle, size: 9,
                color: l?.connected == true ? c.presence : c.muted),
            const SizedBox(width: 5),
            Text(l?.connected == true
                    ? 'Connected'
                    : busy ? 'Busy — sensor paused' : 'Not detected',
                style: TextStyle(fontSize: 11, color: c.muted)),
          ]),
          const SizedBox(height: 10),
          if (l == null && error != null)
            Container(
              width: double.infinity,
              padding: const EdgeInsets.all(10),
              decoration: BoxDecoration(
                color: Colors.red.withValues(alpha: 0.08),
                border: Border.all(color: Colors.red.withValues(alpha: 0.3)),
                borderRadius: BorderRadius.circular(8),
              ),
              child: Row(children: [
                Icon(Icons.error_outline, size: 16, color: Colors.red.shade400),
                const SizedBox(width: 8),
                Expanded(
                  child: Text('Not reaching the clock: $error',
                      style: TextStyle(fontSize: 11.5, color: Colors.red.shade400)),
                ),
              ]),
            )
          else if (l == null)
            Text('Waiting for a reading…', style: TextStyle(color: c.muted))
          else ...[
            // Both pills are always present, and the second is greyed rather
            // than removed when nobody's there. Adding and removing it instead
            // re-laid the row out on every reading -- and with polling several
            // times a second and presence naturally flickering at the edge of
            // detection, that made the whole card visibly jump.
            Row(children: [
              _Pill(label: l.presence ? 'Presence' : 'Empty',
                  on: l.presence, c: c),
              const SizedBox(width: 8),
              _Pill(label: !l.presence ? '—' : (l.moving ? 'Moving' : (l.still ? 'Still' : '—')),
                  on: l.presence, c: c),
            ]),
            const SizedBox(height: 10),
            Text('Distance', style: TextStyle(fontSize: 12, color: c.muted)),
            // Fixed height for the same reason: the value swaps to an em-dash
            // whenever presence drops, and letting the line resize with it
            // shifted everything below.
            SizedBox(
              height: 28,
              child: Align(
                alignment: Alignment.centerLeft,
                child: Text(l.presence ? '${(l.distanceCm / 100).toStringAsFixed(2)} m' : '—',
                    style: TextStyle(fontSize: 22, color: c.title, fontWeight: FontWeight.w600)),
              ),
            ),
          ],
          const SizedBox(height: 10),
          Row(children: [
            Text('Update rate', style: TextStyle(fontSize: 11, color: c.muted)),
            const Spacer(),
            DropdownButton<int>(
              value: pollMs,
              isDense: true,
              underline: const SizedBox.shrink(),
              style: TextStyle(fontSize: 12, color: c.title),
              items: const [
                DropdownMenuItem(value: 300, child: Text('Fast (0.3s)')),
                DropdownMenuItem(value: 500, child: Text('0.5s')),
                DropdownMenuItem(value: 1000, child: Text('1s')),
                DropdownMenuItem(value: 2000, child: Text('Slow (2s)')),
              ],
              onChanged: (v) { if (v != null) onPollMs(v); },
            ),
          ]),
        ],
      ),
    );
  }
}

class _Pill extends StatelessWidget {
  final String label;
  final bool on;
  final ClockColors c;
  const _Pill({required this.label, required this.on, required this.c});
  @override
  Widget build(BuildContext context) => Container(
        padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 5),
        decoration: BoxDecoration(
          color: (on ? c.presence : c.muted).withValues(alpha: 0.15),
          borderRadius: BorderRadius.circular(20),
        ),
        child: Text(label,
            style: TextStyle(fontSize: 12, color: on ? c.presence : c.muted)),
      );
}

/// Dims the display when the room's been empty a while -- works on top of
/// whichever brightness mode (Manual/Schedule/Sun) is active on the clock,
/// not a separate mode of its own. Off by default.
class _DimOverlayCard extends StatefulWidget {
  final bool? dimActive;
  final ClockController ctl;
  const _DimOverlayCard({required this.dimActive, required this.ctl});
  @override
  State<_DimOverlayCard> createState() => _DimOverlayCardState();
}

class _DimOverlayCardState extends State<_DimOverlayCard> {
  bool _filled = false;
  late bool _enabled;
  late int _away;
  late int _timeout;

  void _fill() {
    final cfg = widget.ctl.config;
    if (_filled || cfg == null) return;
    _filled = true;
    _enabled = cfg.presenceDim;
    _away = cfg.presenceAway;
    _timeout = cfg.presenceTimeout;
  }

  @override
  Widget build(BuildContext context) {
    final c = Theme.of(context).extension<ClockColors>()!;
    final cfg = widget.ctl.config;
    _fill();
    if (cfg == null) return const SizedBox.shrink();

    return GlassCard(
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Row(children: [
            Expanded(
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: [
                  Text('Dim when empty', style: TextStyle(fontSize: 14, color: c.title)),
                  const SizedBox(height: 2),
                  Text('Works in Manual, Schedule and Sun mode alike -- '
                      'temporarily overrides whatever brightness the mode '
                      'wants, then hands control back the moment someone '
                      'returns.',
                      style: TextStyle(fontSize: 11, color: c.muted)),
                ],
              ),
            ),
            Switch(
              value: _enabled,
              onChanged: (v) {
                setState(() => _enabled = v);
                widget.ctl.patchConfig({'presenceDim': v});
              },
            ),
          ]),
          if (_enabled) ...[
            const SizedBox(height: 6),
            if (widget.dimActive == true)
              Padding(
                padding: const EdgeInsets.only(bottom: 6),
                child: Text('Currently dimmed — room has been empty a while',
                    style: TextStyle(fontSize: 11.5, color: c.accent)),
              ),
            Text('Away brightness', style: TextStyle(fontSize: 12, color: c.muted)),
            NumberStepper(
              value: _away.clamp(0, 100).toDouble(),
              min: 0, max: 100,
              format: (v) => '${v.round()}%',
              onChanged: (v) {
                setState(() => _away = v.round());
                widget.ctl.patchConfig({'presenceAway': v.round()});
              },
            ),
            const SizedBox(height: 10),
            Text('Minutes with no one detected before dimming',
                style: TextStyle(fontSize: 12, color: c.muted)),
            NumberStepper(
              value: _timeout.clamp(1, 60).toDouble(),
              min: 1, max: 60,
              format: (v) => '${v.round()} min',
              onChanged: (v) {
                setState(() => _timeout = v.round());
                widget.ctl.patchConfig({'presenceTimeout': v.round()});
              },
            ),
          ],
        ],
      ),
    );
  }
}

class _ConfigCard extends StatefulWidget {
  final SensorConfig cfg;
  final VoidCallback onSaved;
  final ClockApi? Function() apiOf;
  // True while calibration/auto-gain is running elsewhere on the screen --
  // the sensor is in config mode the whole time, so any of this card's own
  // config-mode requests would just fail. Disable rather than let that happen
  // silently/confusingly.
  final bool busy;
  const _ConfigCard({required this.cfg, required this.onSaved, required this.apiOf, this.busy = false});
  @override
  State<_ConfigCard> createState() => _ConfigCardState();
}

class _ConfigCardState extends State<_ConfigCard> {
  late double _maxDist = widget.cfg.maxDistanceM;
  late int _delay = widget.cfg.disappearDelaySec;
  bool _busy = false;

  // The sensor persists every config-mode write to its own flash the moment
  // config mode is exited -- there is no such thing as a live-only, unsaved
  // write (confirmed by direct protocol testing: values survive a power
  // cycle even when the module's own explicit "save" command is never sent).
  // So there's only one real action here, not two.
  //
  // Deliberately does NOT touch triggerThresholdDb/motionlessThresholdDb --
  // per-gate thresholds live exclusively in the "Per-gate tuning" card below,
  // which has the live signal graph and per-gate dirty tracking this card
  // never had. Having two places to edit the same 32 numbers, each with its
  // own idea of what changed, was the actual bug: whichever card saved last
  // silently overwrote whatever the other had pending.
  Future<void> _apply() async {
    final api = widget.apiOf();
    if (api == null) return;
    setState(() => _busy = true);
    try {
      final r = await api.setSensorConfig({
        'maxDistanceM': _maxDist,
        'disappearDelaySec': _delay,
      }, save: true);
      if (!r.ok) {
        if (mounted) showToast(context, 'Sensor rejected the write');
      } else if (mounted) {
        showToast(context, 'Saved to sensor');
      }
      widget.onSaved();
    } catch (e) {
      if (mounted) showToast(context, 'Failed: $e');
    } finally {
      if (mounted) setState(() => _busy = false);
    }
  }

  @override
  Widget build(BuildContext context) {
    final c = Theme.of(context).extension<ClockColors>()!;
    return GlassCard(
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Text('Range & timing', style: TextStyle(fontSize: 14, color: c.title)),
          if (widget.cfg.firmware != null) ...[
            const SizedBox(height: 2),
            Text('Firmware ${widget.cfg.firmware}${widget.cfg.serial != null ? ' · SN ${widget.cfg.serial}' : ''}',
                style: TextStyle(fontSize: 11, color: c.muted)),
          ],
          const SizedBox(height: 12),
          Text('Max distance', style: TextStyle(fontSize: 12, color: c.muted)),
          NumberStepper(
            value: _maxDist.clamp(0.7, 10.0),
            min: 0.7, max: 10.0, step: 0.1,
            format: (v) => '${v.toStringAsFixed(1)} m',
            onChanged: (v) => setState(() => _maxDist = double.parse(v.toStringAsFixed(1))),
          ),
          const SizedBox(height: 10),
          Text('Disappearance delay', style: TextStyle(fontSize: 12, color: c.muted)),
          NumberStepper(
            value: _delay.clamp(0, 120).toDouble(),
            min: 0, max: 120,
            format: (v) => '${v.round()}s',
            onChanged: (v) => setState(() => _delay = v.round()),
          ),
          if (widget.cfg.powerInterference == 2)
            Padding(
              padding: const EdgeInsets.only(top: 4),
              child: Text('⚠ Power interference detected on the sensor',
                  style: TextStyle(fontSize: 11, color: Colors.orange.shade400)),
            ),
          Padding(
            padding: const EdgeInsets.only(top: 4),
            child: Text('Per-gate thresholds are in "Per-gate tuning" below.',
                style: TextStyle(fontSize: 10.5, color: c.muted)),
          ),
          const SizedBox(height: 14),
          if (widget.busy)
            Padding(
              padding: const EdgeInsets.only(bottom: 8),
              child: Text('Calibration/auto-gain running elsewhere on this screen — wait for it to finish first.',
                  style: TextStyle(fontSize: 11, color: c.muted)),
            ),
          SizedBox(
            width: double.infinity,
            child: FilledButton(
              onPressed: (_busy || widget.busy) ? null : _apply,
              child: Text(_busy ? 'Saving…' : 'Save to sensor'),
            ),
          ),
          const SizedBox(height: 4),
          Text('Writes to the sensor\'s own flash, survives a power cycle.',
              style: TextStyle(fontSize: 10.5, color: c.muted)),
        ],
      ),
    );
  }
}

class _CalibrationCard extends StatefulWidget {
  final ClockApi? Function() apiOf;
  final ValueChanged<bool>? onBusyChanged;
  const _CalibrationCard({required this.apiOf, this.onBusyChanged});
  @override
  State<_CalibrationCard> createState() => _CalibrationCardState();
}

class _CalibrationCardState extends State<_CalibrationCard> {
  bool _calibrating = false;
  bool _gaining = false;
  int _calPercent = 0;
  String? _result;

  @override
  void initState() {
    super.initState();
    // The card only tracks calibration it itself started -- reopening this
    // screen (switching tabs, or the app being closed and reopened) creates
    // a fresh widget with no memory of that, so a run already in progress
    // (started here earlier, or from outside the app entirely) showed
    // nothing at all. Check the clock's actual status on mount and resume
    // showing/polling it if one's genuinely still running.
    _resumeIfAlreadyRunning();
  }

  Future<void> _resumeIfAlreadyRunning() async {
    final api = widget.apiOf();
    if (api == null) return;
    try {
      final p = await api.calibrationProgress();
      if (!mounted || !p.running) return;
      widget.onBusyChanged?.call(true);
      setState(() {
        _calibrating = true;
        _calPercent = p.percent;
        _result = 'Calibrating… keep the room clear of movement — this can take up to two minutes.';
      });
      try {
        await _pollUntilDone(api);
      } finally {
        widget.onBusyChanged?.call(false);
        if (mounted) setState(() => _calibrating = false);
      }
    } catch (_) {
      // Clock unreachable at mount time -- ignore; normal polling/buttons
      // elsewhere on the screen will surface a real connectivity error.
    }
  }

  // Polls the clock's non-blocking calibration status every second until it
  // reports done -- the start call itself returns instantly (the run happens
  // on the clock's side, in its main loop, not inside that HTTP request), so
  // this is what actually shows live progress instead of a blind wait.
  Future<void> _calibrate() async {
    final api = widget.apiOf();
    if (api == null) return;
    widget.onBusyChanged?.call(true);
    setState(() { _calibrating = true; _calPercent = 0; _result = 'Calibrating… keep the room clear of movement — this can take up to two minutes.'; });
    try {
      await api.startCalibration();
      await _pollUntilDone(api);
    } catch (e) {
      if (mounted) setState(() => _result = 'Failed: $e');
    } finally {
      widget.onBusyChanged?.call(false);
      if (mounted) setState(() => _calibrating = false);
    }
  }

  // Shared by both the button-initiated path and the on-mount resume path.
  // Cleanup (onBusyChanged/_calibrating) is each caller's own responsibility
  // via try/finally -- this just polls and updates _calPercent/_result.
  Future<void> _pollUntilDone(ClockApi api) async {
    while (mounted) {
      await Future.delayed(const Duration(seconds: 1));
      final p = await api.calibrationProgress();
      if (!mounted) return;
      setState(() => _calPercent = p.percent);
      if (!p.done) continue;
      setState(() {
        if (p.ok != true) {
          _result = 'Stopped at ${p.percent}% — try again, or check the sensor is wired.';
          return;
        }
        if (p.interference == true) {
          final mask = p.interferenceGates ?? 0;
          final gates = [for (var g = 0; g < 16; g++) if ((mask >> g) & 1 == 1) g];
          final where = gates.isEmpty ? '' : ' (near ${gates.map(_gateRange).join(', ')})';
          _result = 'Calibration complete, but detected movement in the room$where — '
              'for best results, redo it with the room clear.';
        } else {
          _result = 'Calibration complete.';
        }
      });
      break;
    }
  }

  Future<void> _autoGain() async {
    final api = widget.apiOf();
    if (api == null) return;
    widget.onBusyChanged?.call(true);
    setState(() { _gaining = true; _result = 'Adjusting gain…'; });
    try {
      final r = await api.autoGainSensor();
      setState(() => _result = (r['ok'] == true) ? 'Auto-gain complete.' : 'Auto-gain did not finish.');
    } catch (e) {
      setState(() => _result = 'Failed: $e');
    } finally {
      widget.onBusyChanged?.call(false);
      if (mounted) setState(() => _gaining = false);
    }
  }

  @override
  Widget build(BuildContext context) {
    final c = Theme.of(context).extension<ClockColors>()!;
    return GlassCard(
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Text('Calibration', style: TextStyle(fontSize: 14, color: c.title)),
          const SizedBox(height: 4),
          Text('Auto-calibrate sets the detection thresholds for this room. '
              'Auto-gain corrects the sensor if it\'s saturated. Both take a few seconds.',
              style: TextStyle(fontSize: 11, color: c.muted)),
          const SizedBox(height: 10),
          Row(children: [
            Expanded(
              child: OutlinedButton(
                onPressed: (_calibrating || _gaining) ? null : _calibrate,
                child: Text(_calibrating ? 'Calibrating… $_calPercent%' : 'Auto-calibrate'),
              ),
            ),
            const SizedBox(width: 8),
            Expanded(
              child: OutlinedButton(
                onPressed: (_calibrating || _gaining) ? null : _autoGain,
                child: Text(_gaining ? 'Working…' : 'Auto-gain'),
              ),
            ),
          ]),
          if (_result != null) ...[
            const SizedBox(height: 8),
            Text(_result!, style: TextStyle(fontSize: 12, color: c.accent)),
          ],
        ],
      ),
    );
  }
}

/// The one UART is shared: either the radar has it (sensor works) or the USB
/// serial debug console does. This toggle picks which. Flipping it on pauses
/// the sensor — meant for plugging in USB to debug, with the sensor unplugged.
class _SerialDebugCard extends StatelessWidget {
  final ClockController ctl;
  const _SerialDebugCard({required this.ctl});
  @override
  Widget build(BuildContext context) {
    final c = Theme.of(context).extension<ClockColors>()!;
    final cfg = ctl.config;
    if (cfg == null) return const SizedBox.shrink();
    // The C3 build has no shared-UART conflict to toggle: the USB console
    // runs over native USB and the sensor has its own dedicated UART0 (see
    // HARDWARE.md), unlike the ESP8266 where the two fought over its one
    // hardware UART. serialDebug is hardcoded false and read/acted on
    // nowhere in firmware_c3 -- this toggle would describe a problem this
    // board doesn't have, so it's hidden rather than shown doing nothing.
    if (ctl.info?.isC3 == true) return const SizedBox.shrink();
    final on = cfg.serialDebug;
    return GlassCard(
      child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
        Row(children: [
          Expanded(
            child: Column(crossAxisAlignment: CrossAxisAlignment.start, children: [
              Text('USB serial debug', style: TextStyle(fontSize: 14, color: c.title)),
              const SizedBox(height: 2),
              Text('The sensor and the USB console share one wire, so only one '
                  'runs at a time. Flip this on, then unplug the sensor — the '
                  'console wakes up for USB debugging. The sensor keeps working '
                  'normally until you unplug it; nothing breaks either way. Turn '
                  'off when done.',
                  style: TextStyle(fontSize: 11, color: c.muted)),
            ]),
          ),
          Switch(
            value: on,
            onChanged: ctl.isConnected
                ? (v) => ctl.patchConfig({'serialDebug': v})
                : null,
          ),
        ]),
        if (on)
          Padding(
            padding: const EdgeInsets.only(top: 8),
            child: Text('⚠ Debug armed. Unplug the sensor to use the USB console '
                '— it stays asleep while the sensor is plugged in (the sensor '
                'keeps running). Turn this off to return to normal.',
                style: TextStyle(fontSize: 11.5, color: Colors.orange.shade400)),
          ),
      ]),
    );
  }
}

/// Per-gate threshold tuning. For each ~0.7 m distance slice you set the
/// "detect" level for movement and for motionless targets separately, watching the
/// live signal against it. Loaded on demand (32 reads) so it doesn't slow the
/// screen down for people who never touch it.
class _GateTuningCard extends StatefulWidget {
  final ClockApi? Function() apiOf;
  final SensorState? Function() liveOf;
  final bool engineering;
  final VoidCallback onEngineeringChanged;
  final double maxDistanceM;
  // True while calibration/auto-gain is running elsewhere on the screen --
  // the sensor is in config mode the whole time, so any of this card's own
  // config-mode requests (loading/saving thresholds) would just fail.
  final bool busy;
  const _GateTuningCard({
    required this.apiOf,
    required this.liveOf,
    required this.engineering,
    required this.onEngineeringChanged,
    required this.maxDistanceM,
    this.busy = false,
  });
  @override
  State<_GateTuningCard> createState() => _GateTuningCardState();
}

class _GateTuningCardState extends State<_GateTuningCard> {
  bool _loading = false;
  bool _saving = false;
  // Off by default even once loaded/streaming -- so opening this card just
  // shows the live signal, and dragging a threshold (with its save actions)
  // is a deliberate second step, not something that can happen by accident
  // while just looking at the bars.
  bool _editMode = false;
  String? _error;
  List<double> _trigger = [];
  List<double> _motionless = [];
  // What's actually on the sensor right now (as of the last load/save) --
  // compared against _trigger/_motionless to know whether there's anything unsaved
  // to send. Saving unchanged values is a pointless flash write.
  List<double> _savedTrigger = [];
  List<double> _savedMotionless = [];
  static const double _maxDb = 95;   // sensor's documented threshold range is 0-95 dB

  bool _gateDirty(int i) =>
      i >= _savedTrigger.length || i >= _savedMotionless.length ||
      _trigger[i] != _savedTrigger[i] || _motionless[i] != _savedMotionless[i];
  bool get _anyDirty => List.generate(_trigger.length, (i) => i).any(_gateDirty);

  // One button now does both: turns Full data on and loads thresholds. Used
  // to be two separate steps (a toggle elsewhere, then this button); merging
  // them means there's nothing to forget or get confused about the order of.
  //
  // Always sends the engineering-mode write, rather than checking
  // widget.engineering first and skipping it if that already says true.
  // Engineering mode lives entirely in the sensor's live parser state, not
  // its persisted config -- it silently resets to off on every sensor/clock
  // reboot (including an OTA flash), while widget.engineering is just the
  // app's last-read cache of it. Skipping the write whenever that cache
  // happened to still say "on" meant a reboot since the last read left this
  // button doing nothing louder than a threshold reload -- the live energy
  // bars just silently never appeared. The write is idempotent when already
  // on, so sending it unconditionally costs nothing.
  Future<void> _loadAndStream() async {
    final api = widget.apiOf();
    if (api == null) return;
    setState(() { _loading = true; _error = null; });
    try {
      await api.setSensorConfig({'engineering': true});
      widget.onEngineeringChanged();
      final t = await api.sensorThresholds();
      setState(() {
        // null (a gate that didn't read) falls back to a sane mid value so the
        // slider is still usable rather than pinned at 0.
        _trigger = t.trigger.map((v) => v ?? 35.0).toList();
        _motionless = t.motionless.map((v) => v ?? 35.0).toList();
        _savedTrigger = List.of(_trigger);
        _savedMotionless = List.of(_motionless);
        _loading = false;
      });
    } catch (e) {
      setState(() { _error = '$e'; _loading = false; });
    }
  }

  Future<void> _save() async {
    final api = widget.apiOf();
    if (api == null || _trigger.length != 16 || _motionless.length != 16) return;
    setState(() => _saving = true);
    try {
      await api.setSensorConfig({
        'triggerThresholdDb': _trigger,
        'motionlessThresholdDb': _motionless,
      }, save: true);
      _savedTrigger = List.of(_trigger);
      _savedMotionless = List.of(_motionless);
      if (mounted) showToast(context, 'Saved to sensor');
    } catch (e) {
      if (mounted) showToast(context, 'Failed: $e');
    } finally {
      if (mounted) setState(() => _saving = false);
    }
  }

  @override
  Widget build(BuildContext context) {
    final c = Theme.of(context).extension<ClockColors>()!;
    final loaded = _trigger.length == 16 && _motionless.length == 16;
    final live = widget.liveOf();

    return GlassCard(
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Text('Per-gate tuning', style: TextStyle(fontSize: 14, color: c.title)),
          const SizedBox(height: 2),
          Text('Live signal for each ~0.7 m distance slice.',
              style: TextStyle(fontSize: 11, color: c.muted)),
          if (widget.busy)
            Padding(
              padding: const EdgeInsets.only(top: 4),
              child: Text('Calibration/auto-gain running elsewhere on this screen — wait for it to finish first.',
                  style: TextStyle(fontSize: 11, color: c.muted)),
            ),
          if (!loaded) ...[
            const SizedBox(height: 12),
            if (_error != null) ...[
              Container(
                width: double.infinity,
                padding: const EdgeInsets.all(10),
                decoration: BoxDecoration(
                  color: Colors.red.withValues(alpha: 0.08),
                  border: Border.all(color: Colors.red.withValues(alpha: 0.3)),
                  borderRadius: BorderRadius.circular(8),
                ),
                child: Row(children: [
                  Icon(Icons.error_outline, size: 16, color: Colors.red.shade400),
                  const SizedBox(width: 8),
                  Expanded(
                    child: Text('Could not load thresholds: $_error',
                        style: TextStyle(fontSize: 11.5, color: Colors.red.shade400)),
                  ),
                ]),
              ),
              const SizedBox(height: 8),
            ],
            FilledButton.icon(
              onPressed: (_loading || widget.busy) ? null : _loadAndStream,
              icon: _loading
                  ? const SizedBox(width: 15, height: 15, child: CircularProgressIndicator(strokeWidth: 2))
                  : const Icon(Icons.sensors, size: 16),
              label: Text(_loading ? 'Loading…' : 'Show live gate signal'),
            ),
          ] else ...[
            const SizedBox(height: 10),
            Row(children: [
              Expanded(
                child: Text(
                  _editMode
                      ? 'Drag a marker to set that gate\'s threshold. Signal past the marker = detected.'
                      : 'Viewing only. Turn on editing to adjust thresholds.',
                  style: TextStyle(fontSize: 11, color: c.muted),
                ),
              ),
              const SizedBox(width: 8),
              Text('Edit', style: TextStyle(fontSize: 11, color: c.muted)),
              Switch(value: _editMode, onChanged: widget.busy ? null : (v) => setState(() => _editMode = v)),
            ]),
            const SizedBox(height: 8),
            for (int i = 0; i < 16; i++)
              _gateRow(c, i,
                  triggerEnergy: (live != null && i < live.triggerEnergyDb.length) ? live.triggerEnergyDb[i] : null,
                  motionlessEnergy: (live != null && i < live.motionlessEnergyDb.length) ? live.motionlessEnergyDb[i] : null),
            if (_editMode) ...[
              const SizedBox(height: 4),
              Row(children: [
                Expanded(
                  child: OutlinedButton(
                    onPressed: (_loading || widget.busy) ? null : _loadAndStream,
                    child: const Text('Reload'),
                  ),
                ),
                const SizedBox(width: 8),
                Expanded(
                  child: FilledButton(
                    onPressed: (_saving || !_anyDirty || widget.busy) ? null : _save,
                    child: Text(_saving ? 'Saving…' : (_anyDirty ? 'Save to sensor' : 'Nothing to save')),
                  ),
                ),
              ]),
            ],
          ],
        ],
      ),
    );
  }

  final Set<int> _savingGate = {};

  // Writes just this one gate via the dedicated single-gate endpoint, rather
  // than the full-16 array the bottom "Save to sensor" button uses -- lets a
  // one-gate tweak be saved without re-sending every other gate's value.
  Future<void> _saveGate(int i) async {
    final api = widget.apiOf();
    if (api == null) return;
    setState(() => _savingGate.add(i));
    try {
      final r = await api.setSensorGate(i, triggerDb: _trigger[i], motionlessDb: _motionless[i], save: true);
      if (!r.ok) {
        if (mounted) showToast(context, 'Gate $i: sensor rejected the write');
      } else if (!r.saved) {
        if (mounted) showToast(context, 'Gate $i applied live, but save to sensor flash failed');
      } else {
        _savedTrigger[i] = _trigger[i];
        _savedMotionless[i] = _motionless[i];
        if (mounted) showToast(context, 'Gate $i saved');
      }
    } catch (e) {
      if (mounted) showToast(context, 'Failed: $e');
    } finally {
      if (mounted) setState(() => _savingGate.remove(i));
    }
  }

  Widget _gateRow(ClockColors c, int i, {double? triggerEnergy, double? motionlessEnergy}) {
    final saving = _savingGate.contains(i);
    final dirty = _gateDirty(i);
    // Gates starting beyond the configured max distance still stream live
    // energy (the radar always measures its full physical range regardless
    // of this setting), but the sensor ignores them when deciding
    // moving/still/presence -- dim them so tuning here doesn't look like it
    // should affect detection when it can't.
    final outOfRange = i * _gateWidthM >= widget.maxDistanceM;
    return Opacity(
      opacity: outOfRange ? 0.4 : 1.0,
      child: Padding(
      padding: const EdgeInsets.only(bottom: 10),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Row(children: [
            Expanded(
              child: Text(
                'Gate $i · ${_gateRange(i)}'
                    '${outOfRange && !_gateRange(i).contains('beyond') ? ' (beyond max range)' : ''}',
                style: TextStyle(fontSize: 12, color: c.title, fontWeight: FontWeight.w500),
                overflow: TextOverflow.ellipsis,
              ),
            ),
            // No point offering to save a gate that hasn't actually changed
            // since it was last loaded/saved -- nothing there to write. Also
            // only in edit mode -- can't dirty a gate while just viewing.
            if (_editMode && (dirty || saving))
              InkWell(
                onTap: (saving || widget.busy) ? null : () => _saveGate(i),
                child: Padding(
                  padding: const EdgeInsets.symmetric(horizontal: 4, vertical: 2),
                  child: saving
                      ? SizedBox(
                          width: 12, height: 12,
                          child: CircularProgressIndicator(strokeWidth: 1.5, color: c.accent),
                        )
                      : Text('Save this gate',
                          style: TextStyle(fontSize: 10.5, color: c.accent)),
                ),
              ),
          ]),
          _thresholdRow(c, 'Move', c.accent, triggerEnergy, _trigger[i],
              (v) => setState(() => _trigger[i] = v)),
          _thresholdRow(c, 'Still', c.presence, motionlessEnergy, _motionless[i],
              (v) => setState(() => _motionless[i] = v)),
        ],
      ),
      ),
    );
  }

  // Live energy bar with the threshold as a slider on the same 0–80 dB scale,
  // so "is the signal above the line" is visible at a glance.
  Widget _thresholdRow(ClockColors c, String label, Color color,
      double? energy, double threshold, ValueChanged<double> onChanged) {
    // +/- nudge a fixed 1 dB per tap -- for setting an exact value, the drag
    // handle alone was too imprecise (the old round thumb is a fixed 12px
    // circle regardless of how fine an adjustment you're trying to make).
    void step(double delta) => onChanged((threshold + delta).clamp(0.0, _maxDb));
    return Row(children: [
      SizedBox(width: 34, child: Text(label, style: TextStyle(fontSize: 10, color: c.muted))),
      if (_editMode) _stepButton(c, Icons.remove, () => step(-1)),
      Expanded(
        child: Stack(alignment: Alignment.center, children: [
          if (energy != null)
            ClipRRect(
              borderRadius: BorderRadius.circular(2),
              child: LinearProgressIndicator(
                value: (energy / _maxDb).clamp(0.0, 1.0),
                minHeight: 4,
                backgroundColor: c.divider,
                valueColor: AlwaysStoppedAnimation(color.withValues(alpha: 0.5)),
              ),
            ),
          // The marker itself stays visible while just viewing -- it's useful
          // info (where's the threshold relative to the signal) -- only
          // dragging it is gated on edit mode. Thumb is a thin vertical line,
          // not the default round dot -- much easier to line up precisely
          // against the energy bar underneath it, and still fully draggable.
          IgnorePointer(
            ignoring: !_editMode || widget.busy,
            child: SliderTheme(
              data: SliderTheme.of(context).copyWith(
                trackHeight: 1,
                overlayShape: const RoundSliderOverlayShape(overlayRadius: 14),
                thumbShape: const _LineThumbShape(),
                activeTrackColor: Colors.transparent,
                inactiveTrackColor: Colors.transparent,
                thumbColor: color,
              ),
              child: Slider(
                value: threshold.clamp(0.0, _maxDb),
                min: 0, max: _maxDb,
                onChanged: onChanged,
              ),
            ),
          ),
        ]),
      ),
      if (_editMode) _stepButton(c, Icons.add, () => step(1)),
      SizedBox(
        width: 34,
        child: Text('${threshold.round()}',
            textAlign: TextAlign.right,
            style: TextStyle(fontSize: 10, color: c.muted)),
      ),
    ]);
  }

  Widget _stepButton(ClockColors c, IconData icon, VoidCallback onTap) {
    return InkWell(
      onTap: onTap,
      borderRadius: BorderRadius.circular(4),
      child: Padding(
        padding: const EdgeInsets.symmetric(horizontal: 3, vertical: 4),
        child: Icon(icon, size: 14, color: c.accent),
      ),
    );
  }
}

/// A thin vertical bar instead of the default round dot -- much easier to
/// line up precisely against the energy bar it's overlaid on, since it marks
/// an exact x-position rather than a ~12px-wide circle covering a range of
/// them. Still a real slider thumb: fully draggable, just shaped differently.
class _LineThumbShape extends SliderComponentShape {
  const _LineThumbShape();
  static const double width = 1.5, height = 20;

  @override
  Size getPreferredSize(bool isEnabled, bool isDiscrete) => const Size(width, height);

  @override
  void paint(
    PaintingContext context,
    Offset center, {
    required Animation<double> activationAnimation,
    required Animation<double> enableAnimation,
    required bool isDiscrete,
    required TextPainter labelPainter,
    required RenderBox parentBox,
    required SliderThemeData sliderTheme,
    required TextDirection textDirection,
    required double value,
    required double textScaleFactor,
    required Size sizeWithOverflow,
  }) {
    final canvas = context.canvas;
    final paint = Paint()
      ..color = sliderTheme.thumbColor ?? Colors.white
      ..style = PaintingStyle.fill;
    final rect = Rect.fromCenter(center: center, width: width, height: height);
    canvas.drawRRect(RRect.fromRectAndRadius(rect, Radius.circular(width / 2)), paint);
  }
}
