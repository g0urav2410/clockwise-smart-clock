import 'dart:async';
import 'package:flutter/material.dart';
import 'package:provider/provider.dart';
import '../services/clock_api.dart';
import '../services/clock_controller.dart';
import '../theme/app_theme.dart';

// This screen is shared between the ESP8266 build (firmware_pio) and the
// ESP32-C3 build (firmware_c3), which implement genuinely different debug
// command sets. See ClockInfo.isC3 for how they're told apart. Getting this
// wrong once already shipped the ESP8266's entire command reference to C3
// users, none of which exist on that firmware -- every command in it
// returned "unknown command".
bool _isC3(ClockController ctl) => ctl.info?.isC3 ?? false;

/// Commands that put the physical display into manual/test mode (it stops
/// showing the real time) or write the RTC directly -- these get a
/// confirmation dialog before sending, since there's no way to see the
/// clock's face right now to catch a mistake. Everything else (frequency,
/// logo, notice timing, NTP sync, reads) is a normal reversible-by-re-sending
/// setting change, same risk level as any other settings screen.
///
/// Same set on both boards -- the C3's debug command set has full parity
/// with the ESP8266's now, syntax included, so nothing here needs to know
/// which board it's talking to.
///
/// Matches whole commands, not just a leading character: an earlier version
/// checked cmd[0] alone, which flagged "net" as risky (it starts with the
/// same letter as the manual-step command 'n') even though it's a read-only
/// WiFi status query that never touches the display -- the C3's word
/// commands (help/heap/tasks/radar/net/version) don't exist on the ESP8266,
/// where every command is a single character and this collision couldn't
/// happen, so it went unnoticed until the C3 diagnostics were added.
bool _isRiskyCmd(String cmd, bool isC3) {
  final c = cmd.trim();
  if (c.isEmpty) return false;
  if (RegExp(r'^-?\d+$').hasMatch(c)) return true;       // bare number -> manual pixel
  if (c == 'c' || RegExp(r'^c\d').hasMatch(c)) return true;   // c, c3, c<chip>...
  if (c == 'x' || c == 'n' || c == 'p') return true;
  if (c == 'u' || c.startsWith('u ')) return true;
  return false;
}

/// True for the subset of _isRiskyCmd that specifically enters manual/test
/// display mode (as opposed to 'u', which is risky but doesn't need the
/// auto-resume-on-exit safety net since it doesn't freeze the display).
bool _entersManualMode(String cmd, bool isC3) {
  final c = cmd.trim();
  if (c.isEmpty) return false;
  if (RegExp(r'^-?\d+$').hasMatch(c)) return true;
  if (c == 'c' || RegExp(r'^c\d').hasMatch(c)) return true;
  return c == 'x' || c == 'n' || c == 'p';
}

// ESP8266 (firmware_pio/src/main.cpp's runDebugCmd()) -- split by whether the
// firmware actually writes the effect to flash or the RTC's battery-backed
// registers (survives a reboot/power cycle), vs living only in RAM for the
// current boot. g/a/f call saveConfig(), w/u write the RTC directly;
// everything else is session-only.
// (syntax, description, example to fill in and tap Send).
const _esp8266PersistentCommands = [
  ('a <on> <off>', 'WiFi-down notice timing, seconds', 'a 3 3'),
  ('f <hz>', 'Set OE PWM frequency (100-40000)', 'f3000'),
  ('g', 'Toggle logo LED', 'g'),
  ('w', 'Set RTC to a known value', 'w'),
  ('u <yr> <mo> <dd> <h24> <mn> <s>', 'Set RTC to an exact time', 'u 2026 7 24 16 30 0'),
];

const _esp8266TemporaryCommands = [
  ('s', 'NTP sync now', 's'),
  ('t', 'Read current RTC time', 't'),
  ('v', 'Read raw RTC registers', 'v'),
  ('l', 'Toggle tick log (this session only)', 'l'),
  ('r', 'Resume normal display (undoes manual mode)', 'r'),
  ('<number>', 'Light one output (manual mode)', '42'),
  ('n / p', 'Step manual output forward/back', 'n'),
  ('c <chip 0-6>', 'Light one chip (manual mode)', 'c3'),
  ('x', 'Clear manual display', 'x'),
  ('+ / -', 'Nudge brightness (not saved -- resets on reboot)', '+'),
];

// ESP32-C3 (firmware_c3/components/http/http.cpp's h_debugcmd_post()) --
// full parity with the ESP8266's command set, split the same way: g/a/f/w/u
// write to flash or the RTC, everything else is read-only or session-only.
const _c3PersistentCommands = [
  ('g', 'Toggle logo LED', 'g'),
  ('a <on> <off>', 'WiFi-down notice timing, seconds', 'a 3 3'),
  ('f <hz>', 'Set OE PWM frequency (100-40000)', 'f3000'),
  ('w', 'Set RTC to a known value', 'w'),
  ('u <yr> <mo> <dd> <h24> <mn> <s>', 'Set RTC to an exact time', 'u 2026 7 24 16 30 0'),
];

const _c3TemporaryCommands = [
  ('help', 'List available commands', 'help'),
  ('heap', 'Free / largest-block / minimum-ever heap', 'heap'),
  ('tasks', 'Number of FreeRTOS tasks running', 'tasks'),
  ('radar', 'Radar connection/presence/distance snapshot', 'radar'),
  ('net', 'WiFi connection/IP/RSSI snapshot', 'net'),
  ('version', 'Running firmware version', 'version'),
  ('s', 'NTP sync now', 's'),
  ('t', 'Read current RTC time', 't'),
  ('v', 'Read raw RTC registers', 'v'),
  ('l', 'Toggle verbose logging (this session only)', 'l'),
  ('r', 'Resume normal display (undoes manual mode)', 'r'),
  ('<number>', 'Light one output (manual mode)', '42'),
  ('n / p', 'Step manual output forward/back', 'n'),
  ('c <chip 0-6>', 'Light one chip (manual mode)', 'c3'),
  ('x', 'Clear manual display', 'x'),
  ('+ / -', 'Nudge brightness (not saved -- resets on reboot)', '+'),
];

/// A simple serial-monitor-style view of the clock's small in-RAM event log,
/// plus a command input that mirrors the physical USB debug console -- for
/// debugging without a cable plugged in. Polls rather than streams: the
/// clock's HTTP server handles one request at a time, so a poll-based log is
/// the same tradeoff already made everywhere else in the app.
class DeviceLogScreen extends StatefulWidget {
  const DeviceLogScreen({super.key});
  @override
  State<DeviceLogScreen> createState() => _DeviceLogScreenState();
}

class _DeviceLogScreenState extends State<DeviceLogScreen> {
  Timer? _poll;
  List<String> _lines = [];
  String? _error;
  bool _loading = true;
  bool _autoRefresh = true;
  final _scrollCtl = ScrollController();
  final _cmdCtl = TextEditingController();
  bool _sending = false;

  // Tracks whether THIS screen instance is the one that put the clock into
  // manual mode, so leaving the screen can automatically send 'r' -- without
  // this, walking away after a manual-mode command leaves the real clock
  // face frozen indefinitely with nothing to notice it.
  bool _weEnteredManualMode = false;

  // The clock's web server handles one request at a time, and this screen
  // polls every 3s -- a single collided/slow request is normal, not "the
  // clock went offline". Only show the error screen after a few in a row,
  // same threshold ClockController already uses for the main connection
  // banner, instead of flashing an error on every transient miss.
  int _consecutiveFailures = 0;
  static const _failuresBeforeError = 3;

  ClockApi? _api(BuildContext context) {
    final ctl = context.read<ClockController>();
    if (!ctl.hasDevice) return null;
    return ClockApi(ctl.current!.host, pin: ctl.current!.pin);
  }

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addPostFrameCallback((_) {
      _load();
      _poll = Timer.periodic(const Duration(seconds: 3), (_) {
        if (_autoRefresh) _load();
      });
    });
  }

  @override
  void dispose() {
    _poll?.cancel();
    _scrollCtl.dispose();
    _cmdCtl.dispose();
    if (_weEnteredManualMode) {
      // Fire-and-forget: the screen is gone by the time this would resolve,
      // there's nothing left to update.
      _api(context)?.sendDebugCmd('r');
    }
    super.dispose();
  }

  Future<void> _load() async {
    final api = _api(context);
    if (api == null) return;
    try {
      final lines = await api.deviceLog();
      if (!mounted) return;
      setState(() { _lines = lines; _error = null; _loading = false; _consecutiveFailures = 0; });
      if (_scrollCtl.hasClients &&
          _scrollCtl.position.pixels >= _scrollCtl.position.maxScrollExtent - 40) {
        WidgetsBinding.instance.addPostFrameCallback((_) {
          if (_scrollCtl.hasClients) {
            _scrollCtl.jumpTo(_scrollCtl.position.maxScrollExtent);
          }
        });
      }
    } catch (e) {
      if (!mounted) return;
      _consecutiveFailures++;
      setState(() {
        _loading = false;
        if (_consecutiveFailures >= _failuresBeforeError) _error = '$e';
      });
    }
  }

  Future<void> _send([String? explicitCmd]) async {
    final cmd = (explicitCmd ?? _cmdCtl.text).trim();
    if (cmd.isEmpty || _sending) return;
    final isC3 = _isC3(context.read<ClockController>());

    if (_isRiskyCmd(cmd, isC3)) {
      final ok = await _confirmRisky(cmd, isC3);
      if (ok != true || !mounted) return;
    }

    final api = _api(context);
    if (api == null) return;
    setState(() => _sending = true);
    try {
      final result = await api.sendDebugCmd(cmd);
      if (_entersManualMode(cmd, isC3) && cmd != 'r') _weEnteredManualMode = true;
      if (cmd.trim() == 'r') _weEnteredManualMode = false;
      _cmdCtl.clear();
      if (mounted) {
        setState(() => _lines = [..._lines, '> $cmd']);
        ScaffoldMessenger.of(context).showSnackBar(SnackBar(content: Text(result)));
      }
      await _load();
    } catch (e) {
      if (mounted) {
        ScaffoldMessenger.of(context).showSnackBar(SnackBar(content: Text('Failed: $e')));
      }
    } finally {
      if (mounted) setState(() => _sending = false);
    }
  }

  Future<bool?> _confirmRisky(String cmd, bool isC3) {
    final entersManual = _entersManualMode(cmd, isC3);
    return showDialog<bool>(
      context: context,
      builder: (ctx) => AlertDialog(
        title: const Text('This changes the physical display'),
        content: Text(
          entersManual
              ? '"$cmd" stops the clock from showing the real time and shows '
                'a test pattern instead, until you send "r" to resume. '
                'Since you can\'t see the clock right now, leaving this '
                'screen will automatically resume it for you -- but while '
                'you\'re on this screen it stays in test mode.'
              : '"$cmd" writes the clock\'s real-time clock directly. A wrong '
                'value will make the displayed time wrong until the next '
                'sync.',
        ),
        actions: [
          TextButton(onPressed: () => Navigator.pop(ctx, false), child: const Text('Cancel')),
          FilledButton(onPressed: () => Navigator.pop(ctx, true), child: const Text('Send anyway')),
        ],
      ),
    );
  }

  @override
  Widget build(BuildContext context) {
    final c = Theme.of(context).extension<ClockColors>()!;
    final ctl = context.watch<ClockController>();

    if (!ctl.hasDevice) {
      return Scaffold(
        appBar: AppBar(title: const Text('Device log')),
        body: Center(child: Text('No clock added', style: TextStyle(color: c.muted))),
      );
    }

    final manualModeActive = ctl.state?.manualMode == true;

    return Scaffold(
      appBar: AppBar(
        title: const Text('Device log'),
        actions: [
          IconButton(
            icon: const Icon(Icons.list_alt, size: 20),
            tooltip: 'Command reference',
            onPressed: () => _showReference(context, c, _isC3(ctl)),
          ),
          IconButton(
            icon: Icon(_autoRefresh ? Icons.pause : Icons.play_arrow, size: 20),
            tooltip: _autoRefresh ? 'Pause auto-refresh' : 'Resume auto-refresh',
            onPressed: () => setState(() => _autoRefresh = !_autoRefresh),
          ),
          IconButton(icon: const Icon(Icons.refresh, size: 20), onPressed: _load),
        ],
      ),
      body: Column(
        children: [
          if (manualModeActive)
            Container(
              width: double.infinity,
              color: Colors.orange.withValues(alpha: 0.15),
              padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 8),
              child: Row(children: [
                Icon(Icons.warning_amber_rounded, size: 16, color: Colors.orange.shade400),
                const SizedBox(width: 8),
                Expanded(
                  child: Text(
                    'Manual mode active — the clock is NOT showing the real time.',
                    style: TextStyle(fontSize: 12, color: Colors.orange.shade400, fontWeight: FontWeight.w500),
                  ),
                ),
                TextButton(
                  onPressed: _sending ? null : () => _send('r'),
                  child: const Text('Resume'),
                ),
              ]),
            ),
          Expanded(
            child: Container(
              width: double.infinity,
              color: Colors.black,
              child: _loading
                  ? const Center(child: CircularProgressIndicator())
                  : _error != null
                      ? Center(
                          child: Padding(
                            padding: const EdgeInsets.all(20),
                            child: Column(
                              mainAxisSize: MainAxisSize.min,
                              children: [
                                Text('Could not load the log', style: TextStyle(color: c.muted)),
                                const SizedBox(height: 6),
                                Text(_error!, style: TextStyle(fontSize: 11, color: c.muted), textAlign: TextAlign.center),
                                const SizedBox(height: 12),
                                FilledButton(onPressed: _load, child: const Text('Retry')),
                              ],
                            ),
                          ),
                        )
                      : _lines.isEmpty
                          ? Center(child: Text('No events logged yet', style: TextStyle(color: c.muted, fontSize: 12)))
                          : ListView.builder(
                              controller: _scrollCtl,
                              padding: const EdgeInsets.all(10),
                              itemCount: _lines.length,
                              itemBuilder: (context, i) {
                                final sent = _lines[i].startsWith('> ');
                                return Padding(
                                  padding: const EdgeInsets.symmetric(vertical: 2),
                                  child: Text(
                                    _lines[i],
                                    style: TextStyle(
                                      fontFamily: 'monospace',
                                      fontSize: 12,
                                      color: sent ? const Color(0xFF22D3EE) : const Color(0xFF34D399),
                                    ),
                                  ),
                                );
                              },
                            ),
            ),
          ),
          SafeArea(
            top: false,
            child: Container(
              padding: const EdgeInsets.fromLTRB(10, 8, 10, 8),
              color: c.card2,
              child: Row(children: [
                Expanded(
                  child: TextField(
                    controller: _cmdCtl,
                    style: const TextStyle(fontFamily: 'monospace', fontSize: 13),
                    decoration: InputDecoration(
                      hintText: _isC3(ctl)
                          ? 'command, e.g. heap, radar, 42'
                          : 'command, e.g. s, t, f3000, u 2026 7 24 16 30 0',
                      hintStyle: TextStyle(fontSize: 11, color: c.muted),
                      isDense: true,
                      border: OutlineInputBorder(borderRadius: BorderRadius.circular(8)),
                      contentPadding: const EdgeInsets.symmetric(horizontal: 10, vertical: 10),
                    ),
                    onSubmitted: (_) => _send(),
                  ),
                ),
                const SizedBox(width: 8),
                IconButton.filled(
                  onPressed: _sending ? null : () => _send(),
                  icon: _sending
                      ? const SizedBox(width: 16, height: 16, child: CircularProgressIndicator(strokeWidth: 2))
                      : const Icon(Icons.send, size: 18),
                ),
              ]),
            ),
          ),
        ],
      ),
    );
  }

  void _showReference(BuildContext context, ClockColors c, bool isC3) {
    showModalBottomSheet(
      context: context,
      // Default bottom sheets cap around half the screen height, which fought
      // with the inner ConstrainedBox (asking for up to 60%) and cut the last
      // few "Temporary" commands off with no way to reach them. This lets the
      // sheet actually grow to fit.
      isScrollControlled: true,
      builder: (ctx) => SafeArea(
        child: Padding(
          padding: const EdgeInsets.all(16),
          child: Column(
            mainAxisSize: MainAxisSize.min,
            crossAxisAlignment: CrossAxisAlignment.start,
            children: [
              Text('Commands', style: TextStyle(fontSize: 15, color: c.title, fontWeight: FontWeight.w600)),
              const SizedBox(height: 4),
              Text(
                'Same set the physical USB console takes. Ones marked with '
                '⚠ change what the display shows or write the RTC, and ask '
                'for confirmation before sending.',
                style: TextStyle(fontSize: 11, color: c.muted),
              ),
              const SizedBox(height: 10),
              ConstrainedBox(
                constraints: BoxConstraints(maxHeight: MediaQuery.of(ctx).size.height * 0.75),
                child: SingleChildScrollView(
                  child: Column(
                    crossAxisAlignment: CrossAxisAlignment.start,
                    children: [
                      Text('Persists (survives a reboot)',
                          style: TextStyle(fontSize: 12, color: c.accent, fontWeight: FontWeight.w600)),
                      const SizedBox(height: 4),
                      for (final (cmd, desc, ex) in isC3 ? _c3PersistentCommands : _esp8266PersistentCommands)
                        _cmdRow(ctx, c, cmd, desc, ex, isC3),
                      const SizedBox(height: 14),
                      Text('Temporary (this session/boot only)',
                          style: TextStyle(fontSize: 12, color: c.muted, fontWeight: FontWeight.w600)),
                      const SizedBox(height: 4),
                      for (final (cmd, desc, ex) in isC3 ? _c3TemporaryCommands : _esp8266TemporaryCommands)
                        _cmdRow(ctx, c, cmd, desc, ex, isC3),
                    ],
                  ),
                ),
              ),
            ],
          ),
        ),
      ),
    );
  }

  // Tapping fills the example into the input and closes the sheet, rather
  // than making you memorize/retype the syntax from the reference by hand.
  Widget _cmdRow(BuildContext sheetCtx, ClockColors c, String cmd, String desc, String example, bool isC3) => InkWell(
        onTap: () {
          _cmdCtl.text = example;
          _cmdCtl.selection = TextSelection.collapsed(offset: example.length);
          Navigator.pop(sheetCtx);
        },
        child: Padding(
          padding: const EdgeInsets.symmetric(vertical: 6),
          child: Row(crossAxisAlignment: CrossAxisAlignment.start, children: [
            SizedBox(
              width: 130,
              child: Text(
                (_isRiskyCmd(cmd.split(' ').first, isC3) ? '⚠ ' : '') + cmd,
                style: const TextStyle(fontFamily: 'monospace', fontSize: 12),
              ),
            ),
            Expanded(
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: [
                  Text(desc, style: TextStyle(fontSize: 12, color: c.muted)),
                  const SizedBox(height: 2),
                  Text('e.g. $example',
                      style: TextStyle(fontFamily: 'monospace', fontSize: 11, color: c.accent)),
                ],
              ),
            ),
          ]),
        ),
      );
}
