import 'dart:async';
import 'package:flutter/material.dart';
import 'package:provider/provider.dart';
import '../services/clock_controller.dart';
import '../theme/app_theme.dart';
import '../widgets/clock_card.dart';
import '../widgets/location_sheet.dart';
import '../widgets/seven_segment_clock.dart';
import 'add_device_screen.dart';

// Switch clocks without going through Settings. Deliberately a sheet rather
// than a page: switching is a glance-and-tap, and pushing a whole screen for
// it means two navigations to do one thing.
Future<void> _pickDevice(BuildContext context, ClockController ctl) async {
  final c = Theme.of(context).extension<ClockColors>()!;
  await showModalBottomSheet<void>(
    context: context,
    builder: (sheetCtx) => SafeArea(
      child: Column(
        mainAxisSize: MainAxisSize.min,
        children: [
          Padding(
            padding: const EdgeInsets.fromLTRB(18, 16, 18, 6),
            child: Row(children: [
              Text('Switch clock',
                  style: TextStyle(fontSize: 14, color: c.title)),
            ]),
          ),
          for (final d in ctl.devices)
            ListTile(
              leading: Icon(
                d.chipId == ctl.current?.chipId
                    ? Icons.radio_button_checked
                    : Icons.radio_button_unchecked,
                color: d.chipId == ctl.current?.chipId ? c.accent : c.muted,
              ),
              title: Text(d.name, style: TextStyle(color: c.title)),
              // The address, because two clocks can easily share a name --
              // "Clockwise" is the default on both -- and this is the only
              // thing that reliably tells them apart at a glance.
              subtitle: Text(d.host,
                  style: TextStyle(fontSize: 11, color: c.muted)),
              onTap: () {
                Navigator.of(sheetCtx).pop();
                if (d.chipId != ctl.current?.chipId) ctl.selectDevice(d.chipId);
              },
            ),
        ],
      ),
    ),
  );
}

class HomeScreen extends StatelessWidget {
  const HomeScreen({super.key});

  @override
  Widget build(BuildContext context) {
    final ctl = context.watch<ClockController>();
    final c = Theme.of(context).extension<ClockColors>()!;

    if (!ctl.hasDevice) return const _NoDeviceYet();

    return RefreshIndicator(
      onRefresh: ctl.refresh,
      child: ListView(
        physics: const AlwaysScrollableScrollPhysics(),
        padding: const EdgeInsets.fromLTRB(14, 14, 14, 24),
        children: [
          const ConnectionBanner(),
          const LocationWarningBanner(),
          // Tapping the clock's own name switches clocks. The name is already
          // the thing identifying which clock you are looking at, so it is the
          // obvious thing to press to change it -- and it costs no space, which
          // a separate control on a screen this dense would.
          //
          // The affordance only appears with more than one clock added. A
          // switcher offering a single choice is a control that does nothing.
          GlassCard(
            child: InkWell(
              onTap: ctl.devices.length > 1 ? () => _pickDevice(context, ctl) : null,
              borderRadius: BorderRadius.circular(12),
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: [
                  Row(children: [
                    Expanded(
                      child: Row(children: [
                        Flexible(
                          child: Text(ctl.current!.name,
                              overflow: TextOverflow.ellipsis,
                              style: TextStyle(
                                  fontSize: 17,
                                  fontWeight: FontWeight.w500,
                                  color: c.title)),
                        ),
                        if (ctl.devices.length > 1) ...[
                          const SizedBox(width: 6),
                          Icon(Icons.unfold_more, size: 18, color: c.muted),
                        ],
                      ]),
                    ),
                    OnlinePill(online: ctl.isConnected),
                  ]),
                  const SizedBox(height: 3),
                  Text(ctl.current!.host,
                      style: TextStyle(fontSize: 11, color: c.muted)),
                ],
              ),
            ),
          ),
          const _ClockTimeCard(),
          GlassCard(
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Row(children: [
                  Icon(Icons.light_mode_outlined, size: 15, color: c.muted),
                  const SizedBox(width: 8),
                  Text('Brightness', style: TextStyle(fontSize: 13, color: c.title)),
                  const Spacer(),
                  Text('${ctl.state?.brightness ?? 0}%',
                      style: TextStyle(
                          fontSize: 13,
                          fontWeight: FontWeight.w500,
                          color: c.accent)),
                ]),
                const SizedBox(height: 10),
                GradientBar(fraction: (ctl.state?.brightness ?? 0) / 100),
              ],
            ),
          ),
          GlassCard(
            child: GridView.count(
              crossAxisCount: 2,
              shrinkWrap: true,
              physics: const NeverScrollableScrollPhysics(),
              mainAxisSpacing: 8,
              crossAxisSpacing: 8,
              childAspectRatio: 2.6,
              children: [
                // The word, not the number. A chip this size has room for one
                // thing, and "Good" is readable at a glance in a way that
                // "-43 dBm" is not -- the dBm figure is still on the device
                // health card for when the actual value matters.
                StatChip(
                  value: ctl.state == null ? '—' : ctl.state!.signalQuality,
                  label: 'WIFI SIGNAL',
                  valueColor: ctl.state?.signalWeak == true ? c.amber : null,
                ),
                StatChip(
                  value: ctl.state == null ? '—' : _uptime(ctl.state!.uptimeMinutes),
                  label: 'UPTIME',
                ),
                StatChip(
                  value: ctl.state?.mqttConnected == true ? 'Connected' : 'Off',
                  label: 'MQTT / HA',
                ),
              ],
            ),
          ),
          GlassCard(
            child: Row(children: [
              Expanded(
                child: Column(
                  crossAxisAlignment: CrossAxisAlignment.start,
                  children: [
                    Text('Time sync', style: TextStyle(fontSize: 13, color: c.title)),
                    const SizedBox(height: 2),
                    Text(
                      (ctl.state?.lastSync.isNotEmpty ?? false)
                          ? 'Last synced ${ctl.state!.lastSync}'
                          : 'Never synced',
                      style: TextStyle(fontSize: 11, color: c.muted),
                    ),
                  ],
                ),
              ),
              TextButton.icon(
                onPressed: ctl.isConnected
                    ? () async {
                        final ok = await ctl.syncTime();
                        if (context.mounted) {
                          showToast(context, ok ? 'Synced' : 'Sync failed');
                        }
                      }
                    : null,
                icon: const Icon(Icons.sync, size: 16),
                label: const Text('Sync now'),
              ),
            ]),
          ),
        ],
      ),
    );
  }

  static String _uptime(int minutes) {
    if (minutes < 60) return '$minutes min';
    final h = minutes ~/ 60;
    if (h < 24) return '${h}h ${minutes % 60}m';
    return '${h ~/ 24}d ${h % 24}h';
  }
}

/// What the clock itself thinks the time is. This is the whole point of the
/// device, so it leads the screen — and because it's the clock's own RTC and
/// not the phone's clock, drift shows up here instead of hiding.
///
/// Styled to echo the physical clock face / HA Lovelace card (big glowing
/// digits, blinking colon, connection dot) rather than looking like a
/// generic status row, since this is meant to feel like a mini clock-face,
/// not just a data field.
class _ClockTimeCard extends StatefulWidget {
  const _ClockTimeCard();

  @override
  State<_ClockTimeCard> createState() => _ClockTimeCardState();
}

class _ClockTimeCardState extends State<_ClockTimeCard> {
  late final Timer _blinkTimer;
  bool _colonOn = true;

  // On for 800ms, a brief 200ms blank each second — one clear flash per
  // second (like a tick), rather than a 50/50 on/off that takes two seconds
  // per cycle and is hard to count by eye. Matches the HA card's animation
  // and the physical clock's LED colon (see `colonOn` in main.cpp).
  void _scheduleBlink() {
    setState(() => _colonOn = true);
    Timer(const Duration(milliseconds: 800), () {
      if (!mounted) return;
      setState(() => _colonOn = false);
    });
  }

  @override
  void initState() {
    super.initState();
    _scheduleBlink();
    _blinkTimer = Timer.periodic(const Duration(milliseconds: 1000), (_) => _scheduleBlink());
  }

  @override
  void dispose() {
    _blinkTimer.cancel();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final ctl = context.watch<ClockController>();
    final c = Theme.of(context).extension<ClockColors>()!;
    final s = ctl.state;

    // Older firmware doesn't send these — show nothing rather than a wrong time.
    if (s == null || !s.rtcOk || s.prettyTime == null) {
      return const SizedBox.shrink();
    }

    // Against what the clock's *own* timezone says it should be, not against
    // the phone. A clock deliberately set to London is 4h30 from an Indian
    // phone, and comparing the two called that drift and told the user to
    // re-sync a clock that was perfectly correct.
    //
    // Only when the offset is actually the clock's, though -- from the device
    // itself, or from a zone this phone saved. Without either it falls back to
    // this phone's own offset, which is the very comparison that produced the
    // false alarm. Better to say nothing than to accuse a correct clock.
    final knowsZone = ctl.knowsClockTz;
    final expected = DateTime.now()
        .toUtc()
        .add(Duration(minutes: (ctl.previewTzHours * 60).round()));
    final expectedMinutes = expected.hour * 60 + expected.minute;
    final parts = s.time!.split(':');
    final clockMinutes =
        (int.tryParse(parts[0]) ?? 0) * 60 + (int.tryParse(parts[1]) ?? 0);
    var diff = (expectedMinutes - clockMinutes).abs();
    if (diff > 720) diff = 1440 - diff; // wrap around midnight
    final drifted = knowsZone && diff >= 2;

    final online = ctl.isConnected;

    // s.time is 24h "HH:MM:SS" from /api/state; the physical clock face (and
    // the HA card, fed from the MQTT "time" entity) shows 12h "H:MM" with no
    // leading zero — match that so the digits read the same everywhere.
    final tParts = s.time!.split(':');
    final hour24 = int.tryParse(tParts[0]) ?? 0;
    final hour12raw = hour24 % 12 == 0 ? 12 : hour24 % 12;
    // Mirrors the minute side: single-digit hours (1-9) reserve a blank slot
    // on the OUTER/far side (away from the colon) rather than collapsing to
    // one digit box -- without this, the hour and minute sides looked
    // inconsistent (minute showed a dim reserved slot, hour didn't).
    final hour12 = hour12raw < 10 ? ' $hour12raw' : '$hour12raw';
    // Single-digit minutes sit next to the colon with the outer slot blank
    // (' ' renders as a spacer box in SevenSegRow), matching the firmware's
    // physical LED layout: the near-colon slot lights up first, not the far
    // one. On the hour (minute 0), both minute digits go dark, same as the
    // real clock face.
    final minuteVal = int.tryParse(tParts.length > 1 ? tParts[1] : '0') ?? 0;
    // Mirrors firmware's cfg.zeroPadMin exactly (only the minutes side can do
    // this -- the hour's tens digit is a half-digit wired for "1" alone, so
    // it can never show a real "0"). Without reading this setting, the app's
    // own face preview silently disagreed with the physical clock whenever
    // "Leading zero on minutes" was turned on.
    final zeroPad = ctl.config?.zeroPad ?? false;
    final minuteStr = zeroPad
        ? minuteVal.toString().padLeft(2, '0')
        : (minuteVal == 0 ? '  ' : (minuteVal < 10 ? '$minuteVal ' : '$minuteVal'));

    // date is "YYYY-MM-DD"; the face shows D / M(no leading zero) / Y, same
    // split the HA card does.
    final dParts = (s.date ?? '').split('-');
    final yearStr = dParts.isNotEmpty ? dParts[0] : '';
    final monthStr = dParts.length > 1 ? (int.tryParse(dParts[1])?.toString() ?? '') : '';
    final dayStr = dParts.length > 2 ? dParts[2] : '';

    // dow from /api/state is 0=Sun..6=Sat; the day column reads Mon..Sun.
    final monSunIndex = s.dow == null ? -1 : (s.dow! + 6) % 7;

    return GlassCard(
      padding: EdgeInsets.zero,
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          SevenSegPanel(
            // IntrinsicWidth makes the whole face size to its own content
            // instead of stretching to the card's full width -- without it,
            // the amber bar and D/M/Y row (both of which "expand to fill"
            // when given loose-but-bounded width) dragged the entire panel
            // out to full card width regardless of how tight the digit row
            // itself was, which is what made it look stretched with a lot
            // of dead space around a single hour digit.
            child: Center(
              child: IntrinsicWidth(
                child: Opacity(
                  opacity: online ? 1 : 0.35,
                  // One shared scale so every piece (digits, colon dots,
                  // day-column labels, D/M/Y) grows together -- otherwise
                  // bumping just the digit height leaves the fixed-pixel
                  // bits (colon, labels) the old size, looking small next
                  // to the now-bigger digits.
                  child: Builder(builder: (context) {
                    const scale = 1.25;
                    const timeH = 82.0 * scale;
                    const dateH = 34.0 * scale;
                    return Column(
                      children: [
                        Row(
                          mainAxisSize: MainAxisSize.min,
                          crossAxisAlignment: CrossAxisAlignment.center,
                          children: [
                            SevenSegDowColumn(monSunIndex: monSunIndex, scale: scale),
                            const SizedBox(width: 12),
                            SevenSegRow(hour12, height: timeH),
                            const SizedBox(width: 5),
                            SevenSegColon(
                              dotsOn: _colonOn && online,
                              logoOn: online && (ctl.config?.logo ?? false),
                              height: timeH,
                              scale: scale,
                            ),
                            const SizedBox(width: 5),
                            SevenSegRow(minuteStr, height: timeH),
                          ],
                        ),
                        const SevenSegAmberBar(),
                        Row(
                          mainAxisSize: MainAxisSize.min,
                          children: [
                            SevenSegLabeledGroup(value: dayStr, label: 'D', height: dateH),
                            const SizedBox(width: 17),
                            SevenSegLabeledGroup(value: monthStr, label: 'M', height: dateH),
                            const SizedBox(width: 17),
                            SevenSegLabeledGroup(value: yearStr, label: 'Y', height: dateH),
                          ],
                        ),
                      ],
                    );
                  }),
                ),
              ),
            ),
          ),
          // No separate "Connected/Offline" row here -- the device card
          // above already shows an OnlinePill with the same status, so this
          // was just repeating it.
          if (!drifted) const SizedBox(height: 12),
          if (drifted)
            Padding(
              padding: const EdgeInsets.fromLTRB(14, 8, 14, 12),
              child: Row(children: [
                Icon(Icons.error_outline, size: 14, color: c.amber),
                const SizedBox(width: 6),
                Expanded(
                  child: Text(
                    'Clock is ${diff}m off for its timezone — try Sync now.',
                    style: TextStyle(fontSize: 11, color: c.amber),
                  ),
                ),
              ]),
            ),
        ],
      ),
    );
  }
}

void showToast(BuildContext context, String msg) =>
    ScaffoldMessenger.of(context).showSnackBar(SnackBar(content: Text(msg)));

/// Explicit connection state, so the UI never sits on stale values pretending
/// to be live.
class ConnectionBanner extends StatelessWidget {
  const ConnectionBanner({super.key});

  @override
  Widget build(BuildContext context) {
    final ctl = context.watch<ClockController>();
    final c = Theme.of(context).extension<ClockColors>()!;

    final String text;
    final Color color;
    final IconData icon;

    switch (ctl.status) {
      case ConnStatus.connected:
      case ConnStatus.idle:
        return const SizedBox.shrink();
      case ConnStatus.searching:
        text = 'Looking for ${ctl.current?.name ?? "the clock"}…';
        color = c.amber;
        icon = Icons.wifi_find;
      case ConnStatus.unauthorized:
        text = 'PIN required — set it in Settings → Advanced';
        color = Colors.red;
        icon = Icons.lock_outline;
      case ConnStatus.unreachable:
        text = "Can't reach the clock. Same WiFi? Tap to retry.";
        color = Colors.red;
        icon = Icons.cloud_off;
    }

    return GestureDetector(
      onTap: ctl.refresh,
      // Long-press shows the underlying error. Failures here are usually
      // refused/timed-out connections, which never reach the firmware and so
      // leave nothing in its serial log — this is the only place to see them.
      onLongPress: ctl.lastError == null
          ? null
          : () => showDialog(
                context: context,
                builder: (_) => AlertDialog(
                  title: const Text('Last connection error'),
                  content: SelectableText(ctl.lastError!),
                  actions: [
                    TextButton(
                      onPressed: () => Navigator.pop(context),
                      child: const Text('Close'),
                    ),
                  ],
                ),
              ),
      child: Container(
        margin: const EdgeInsets.only(bottom: 10),
        padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 10),
        decoration: BoxDecoration(
          color: color.withValues(alpha: 0.12),
          border: Border.all(color: color.withValues(alpha: 0.3), width: 0.5),
          borderRadius: BorderRadius.circular(12),
        ),
        child: Row(children: [
          Icon(icon, size: 16, color: color),
          const SizedBox(width: 8),
          Expanded(
            child: Text(text,
                style: TextStyle(
                    fontSize: 12, color: color, fontWeight: FontWeight.w500)),
          ),
        ]),
      ),
    );
  }
}

/// The WiFi setup portal (browser-based) only ever sends the timezone rule,
/// never coordinates -- so a clock that's only ever been through the portal
/// is silently sitting on the firmware's placeholder lat/lon (near Greenwich)
/// while showing a real timezone. Sun mode then computes sunrise/sunset for
/// the wrong place entirely and displays it in the right timezone, which
/// looks like nonsense (e.g. sunset at 1am). Catch that exact placeholder and
/// nudge toward Settings -- Device -- Location, the only place that actually
/// sets real coordinates.
class LocationWarningBanner extends StatelessWidget {
  const LocationWarningBanner({super.key});

  static bool _isPlaceholder(double lat, double lon) =>
      (lat - 51.48).abs() < 0.01 && lon.abs() < 0.01;

  @override
  Widget build(BuildContext context) {
    final ctl = context.watch<ClockController>();
    final c = Theme.of(context).extension<ClockColors>()!;
    final cfg = ctl.config;
    if (cfg == null || !_isPlaceholder(cfg.lat, cfg.lon)) {
      return const SizedBox.shrink();
    }

    return GestureDetector(
      onTap: () => showLocationSheet(context),
      child: Container(
        margin: const EdgeInsets.only(bottom: 10),
        padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 10),
        decoration: BoxDecoration(
          color: c.amber.withValues(alpha: 0.12),
          border: Border.all(color: c.amber.withValues(alpha: 0.3), width: 0.5),
          borderRadius: BorderRadius.circular(12),
        ),
        child: Row(children: [
          Icon(Icons.location_off_outlined, size: 16, color: c.amber),
          const SizedBox(width: 8),
          Expanded(
            child: Text(
              "No real location set yet — Sun mode won't be accurate. Tap to set it.",
              style: TextStyle(fontSize: 12, color: c.amber, fontWeight: FontWeight.w500),
            ),
          ),
        ]),
      ),
    );
  }
}

class _NoDeviceYet extends StatelessWidget {
  const _NoDeviceYet();

  @override
  Widget build(BuildContext context) {
    final c = Theme.of(context).extension<ClockColors>()!;
    return Center(
      child: Padding(
        padding: const EdgeInsets.all(28),
        child: Column(
          mainAxisAlignment: MainAxisAlignment.center,
          children: [
            Icon(Icons.watch_outlined, size: 48, color: c.muted),
            const SizedBox(height: 16),
            Text('No clock added yet', style: TextStyle(fontSize: 16, color: c.title)),
            const SizedBox(height: 6),
            Text(
              'Add your clock to see its status and control it.',
              textAlign: TextAlign.center,
              style: TextStyle(fontSize: 12, color: c.muted),
            ),
            const SizedBox(height: 20),
            FilledButton.icon(
              onPressed: () => Navigator.of(context).push(
                MaterialPageRoute(builder: (_) => const AddDeviceScreen()),
              ),
              icon: const Icon(Icons.add, size: 18),
              label: const Text('Add a clock'),
            ),
          ],
        ),
      ),
    );
  }
}
