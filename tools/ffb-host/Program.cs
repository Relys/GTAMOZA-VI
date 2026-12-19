using System.Diagnostics;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Text.Json;
using Vortice.DirectInput;

namespace GTAMOZA.FfbHost;

/// <summary>
/// UDP 29756 → DirectInput ConstantForce on MOZA R5.
/// MOZA requires Exclusive acquire for actuators; HID input often still works
/// for GTAMOZA because GTA is driven via our plugin, not DirectInput.
/// </summary>
static class Program
{
    // MozaVI port (local change, 2026-12-16): Windows sleeps in 15.6 ms steps unless a process asks for finer ones, so
    // the loop's Sleep(2) ran it at ~64 Hz and the wheel's position went to the game ~70 times a second. With 1 ms the
    // axis is read and sent every ~2 ms; the force feedback part keeps its old ~15.6 ms beat (FfbPassMs), so its
    // per-pass smoothing feels as before.
    [System.Runtime.InteropServices.DllImport("winmm.dll")]
    static extern uint timeBeginPeriod(uint uPeriod);
    const double FfbPassMs = 15.6;
    // ikt's model (2026-12-16): its commands come up to 125 a second from MozaVI's physics-rate tyre data, and its ramp
    // and rim speed are timed, not per pass, so its passes run every 4 ms.
    const double IktPassMs = 4.0;
    const int CmdPort = 29756;
    const int AxisPort = 29758;
    const int DiNominal = 10_000;
    /// <summary>Learned at startup: +DI force moves rim in +angle when +1.</summary>
    static int ForcePolarity = 1;
    /// <summary>
    /// DI multiplier for spring: Apply(CenterPolarity * (-norm * k)) must reduce |norm|.
    /// Defaults to ForcePolarity; calibrated at startup when possible.
    /// </summary>
    static int CenterPolarity = 1;
    /// <summary>
    /// Set when this start measured the direction clearly: the nudge moved the rim and the centring probe agreed with
    /// it. Otherwise (hands on the rim, the base still waking) the saved direction from an earlier clear start is
    /// used; the old default of +1 inverted every force on an R5 that needs -1 (2026-12-16: the rim pulled to lock
    /// at low speed).
    /// </summary>
    static bool PolarityMeasured = false;
    static bool ForceMeasured = false;
    static string PolarityFile => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "GTA Moza Drive", "ffb-polarity.txt");

    static void ResolvePolarity()
    {
        int saved = 0;
        try
        {
            if (File.Exists(PolarityFile) && int.TryParse(File.ReadAllText(PolarityFile).Trim(), out int v) && (v == 1 || v == -1))
                saved = v;
        }
        catch { }
        if (PolarityMeasured)
        {
            if (saved != CenterPolarity)
            {
                try
                {
                    Directory.CreateDirectory(Path.GetDirectoryName(PolarityFile)!);
                    File.WriteAllText(PolarityFile, CenterPolarity.ToString());
                }
                catch { }
            }
            Console.WriteLine($"[ffb-host] polarity {CenterPolarity} measured" + (saved != 0 && saved != CenterPolarity ? $" (saved was {saved}; replaced)" : " (saved)"));
        }
        else if (saved != 0)
        {
            ForcePolarity = CenterPolarity = saved;
            Console.WriteLine($"[ffb-host] polarity not measured clearly at start; using the saved {saved}");
        }
        else
        {
            Console.WriteLine($"[ffb-host] polarity not measured clearly and none saved; assuming {CenterPolarity}");
        }
    }

    [STAThread]
    static void Main()
    {
        ApplicationConfiguration.Initialize();
        using var form = new HiddenForm();
        form.ShowInTaskbar = false;
        form.WindowState = FormWindowState.Minimized;
        form.Opacity = 0;
        form.Show();
        form.Activate();

        IDirectInput8? di = null;
        IDirectInputDevice8? device = null;
        IDirectInputEffect? effect = null;

        try
        {
            di = DInput.DirectInput8Create();
            var devices = di.GetDevices(DeviceClass.GameControl, DeviceEnumerationFlags.AttachedOnly);
            Guid? picked = null;
            string pickedName = "";
            foreach (var inst in devices)
            {
                var name = inst.ProductName ?? "";
                var lower = name.ToLowerInvariant();
                if (lower.Contains("moza") || lower.Contains("r5") || lower.Contains("wheelbase") || lower.Contains("wheel"))
                {
                    picked = inst.InstanceGuid;
                    pickedName = name;
                    if (lower.Contains("moza")) break;
                }
            }

            if (picked == null)
            {
                foreach (var inst in devices)
                {
                    try
                    {
                        using var probe = di.CreateDevice(inst.InstanceGuid);
                        if ((probe.Capabilities.Flags & DeviceFlags.ForceFeedback) != 0)
                        {
                            picked = inst.InstanceGuid;
                            pickedName = inst.ProductName ?? "FFB device";
                            break;
                        }
                    }
                    catch { /* skip */ }
                }
            }

            if (picked == null)
            {
                Console.Error.WriteLine("[ffb-host] No FFB device found");
                return;
            }

            device = di.CreateDevice(picked.Value);
            device.SetDataFormat<RawJoystickState>();
            // MozaVI port (local change): the axis maths below assume 0..65535 with 32767.5 at centre, but the range was
            // never set, so a device reporting another range pins steer at ±1. Set it explicitly.
            try
            {
                device.Properties.Range = new InputRange(0, 65535);
                Console.WriteLine("[ffb-host] axis range set to 0..65535");
            }
            catch (Exception ex) { Console.WriteLine("[ffb-host] axis range not set: " + ex.Message); }

            // MOZA will not enable actuators without Exclusive (see DIERR_NOTEXCLUSIVEACQUIRED).
            bool exclusive = false;
            try
            {
                device.SetCooperativeLevel(
                    form.Handle,
                    CooperativeLevel.Background | CooperativeLevel.Exclusive);
                device.Acquire();
                exclusive = true;
                Console.WriteLine("[ffb-host] Exclusive acquire OK on " + pickedName);
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine("[ffb-host] Exclusive failed: " + ex.Message);
                Console.Error.WriteLine("[ffb-host] Close Pit House / other FFB apps, then retry.");
                try
                {
                    device.Unacquire();
                }
                catch { }

                try
                {
                    device.SetCooperativeLevel(
                        form.Handle,
                        CooperativeLevel.Background | CooperativeLevel.NonExclusive);
                    device.Acquire();
                    Console.WriteLine("[ffb-host] Fell back to NonExclusive (forces may be silent)");
                }
                catch (Exception ex2)
                {
                    Console.Error.WriteLine("[ffb-host] Acquire failed: " + ex2.Message);
                    return;
                }
            }

            try
            {
                device.SendForceFeedbackCommand(ForceFeedbackCommand.Reset);
            }
            catch { /* optional */ }

            try
            {
                device.SendForceFeedbackCommand(ForceFeedbackCommand.SetActuatorsOn);
                Console.WriteLine("[ffb-host] Actuators ON");
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine("[ffb-host] SetActuatorsOn failed: " + ex.Message);
                if (!exclusive)
                {
                    Console.Error.WriteLine("[ffb-host] Without Exclusive, MOZA will not output force.");
                }
            }

            var cf = new ConstantForce { Magnitude = 0 };
            var effectParams = new EffectParameters
            {
                Flags = EffectFlags.Cartesian | EffectFlags.ObjectOffsets,
                Duration = int.MaxValue,
                SamplePeriod = 0,
                Gain = DiNominal,
                TriggerButton = -1,
                TriggerRepeatInterval = 0,
                StartDelay = 0,
            };
            effectParams.SetAxes(new[] { 0 }, new[] { 0 });
            effectParams.Parameters = cf;

            effect = device.CreateEffect(EffectGuid.ConstantForce, effectParams);
            effect.Start();
            Console.WriteLine("[ffb-host] ready on " + pickedName + (exclusive ? " (Exclusive)" : " (NonExclusive)"));

            try
            {
                RunStartupAngleDemo(device, effect, effectParams, cf);
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine("[ffb-host] startup demo failed: " + ex.Message);
                try { ApplyMagnitude(effect, effectParams, cf, 0); } catch { }
            }
            ResolvePolarity();

            UdpClient? udp = null;
            for (int attempt = 1; attempt <= 8; attempt++)
            {
                try
                {
                    udp = new UdpClient(new IPEndPoint(IPAddress.Loopback, CmdPort));
                    udp.Client.ReceiveTimeout = 50;
                    break;
                }
                catch (SocketException ex) when (ex.SocketErrorCode == SocketError.AddressAlreadyInUse)
                {
                    Console.Error.WriteLine($"[ffb-host] UDP {CmdPort} busy (try {attempt}/8) — waiting");
                    Thread.Sleep(350);
                }
            }
            if (udp == null)
            {
                Console.Error.WriteLine($"[ffb-host] could not bind UDP {CmdPort} — another gtamoza-ffb still running?");
                return;
            }

            using (udp)
            using (var axisUdp = new UdpClient())
            {
            var axisEp = new IPEndPoint(IPAddress.Loopback, AxisPort);
            var remote = new IPEndPoint(IPAddress.Any, 0);
            int gameMag = 0;
            double centerGain = 0.6;
            double dampGain = 0.25;
            double frictionGain = 0.15;
            double inertiaGain = 0.14;
            double springSm = 0;
            double prevNorm = 0;
            double prevDNorm = 0;
            int lastOut = int.MinValue;
            var lastBeat = DateTime.UtcNow;
            var lastAxisSend = DateTime.UtcNow;
            try { timeBeginPeriod(1); } catch { /* winmm missing: the old ~64 Hz */ }
            var ffbClock = Stopwatch.StartNew();
            double lastFfbPassMs = -FfbPassMs;
            var lastRawLog = DateTime.MinValue;
            var lastReacqLog = DateTime.MinValue;
            var lastForceApply = DateTime.UtcNow;
            var lastEffectLog = DateTime.MinValue;
            // MozaVI port (local change): the last command was ikt's model ("model":"ikt"); see IktFfb below
            bool iktMode = false;
            string? effectLogPath = Environment.GetEnvironmentVariable("GTAMOZA_FFB_LOG");
            if (!string.IsNullOrWhiteSpace(effectLogPath))
            {
                Console.WriteLine("[ffb-host] effect log → " + effectLogPath);
                AppendEffectLog(effectLogPath, new Dictionary<string, object?>
                {
                    ["kind"] = "host_session",
                    ["ts"] = DateTimeOffset.UtcNow.ToUnixTimeMilliseconds(),
                    ["iso"] = DateTime.UtcNow.ToString("o"),
                    ["forcePolarity"] = ForcePolarity,
                    ["centerPolarity"] = CenterPolarity,
                });
            }

            while (true)
            {
                try
                {
                    try { device.Poll(); }
                    catch
                    {
                        try
                        {
                            device.Acquire();
                            if ((DateTime.UtcNow - lastReacqLog).TotalSeconds > 2)
                            {
                                lastReacqLog = DateTime.UtcNow;
                                Console.WriteLine("[ffb-host] re-acquired device");
                            }
                        }
                        catch { /* keep trying */ }
                    }

                    double norm = 0;
                    double yNorm = 0;
                    double zNorm = 0;
                    double rzNorm = 0;
                    double s0Norm = 0;
                    double leftTravel = 0;
                    double rightTravel = 0;
                    uint btnMask = 0;
                    uint btnMaskHi = 0;  // MozaVI port (local change): buttons 32-63 (wheel indicator buttons)
                    // MozaVI port (local change): buttons 64-95 and 96-127. Accessories on the wheelbase report up
                    // there: the HGP shifter's 3rd gear is DirectInput button 115 (Windows' button 116).
                    uint btnMask2 = 0, btnMask3 = 0;
                    try
                    {
                        var state = device.GetCurrentState<JoystickState, RawJoystickState, JoystickUpdate>();
                        norm = (state.X - 32767.5) / 32767.5;
                        if ((DateTime.UtcNow - lastRawLog).TotalMilliseconds >= 1000)
                        {
                            lastRawLog = DateTime.UtcNow;
                            Console.WriteLine($"[ffb-host] raw X={state.X} Y={state.Y} Z={state.Z} Rz={state.RotationZ} S0={(state.Sliders != null && state.Sliders.Length > 0 ? state.Sliders[0] : -1)} steer={norm:0.###}");
                        }
                        if (norm > 1) norm = 1;
                        if (norm < -1) norm = -1;
                        // Combined clutch paddles often on Y; also probe Z/Rz/Slider0
                        yNorm = (state.Y - 32767.5) / 32767.5;
                        if (yNorm > 1) yNorm = 1;
                        if (yNorm < -1) yNorm = -1;
                        zNorm = (state.Z - 32767.5) / 32767.5;
                        if (zNorm > 1) zNorm = 1;
                        if (zNorm < -1) zNorm = -1;
                        rzNorm = (state.RotationZ - 32767.5) / 32767.5;
                        if (rzNorm > 1) rzNorm = 1;
                        if (rzNorm < -1) rzNorm = -1;
                        if (state.Sliders != null && state.Sliders.Length > 0)
                        {
                            s0Norm = (state.Sliders[0] - 32767.5) / 32767.5;
                            if (s0Norm > 1) s0Norm = 1;
                            if (s0Norm < -1) s0Norm = -1;
                        }
                        // Independent clutch axes: positive travel each side (Y− / Y+ or Z/Rz)
                        leftTravel = yNorm < 0 ? -yNorm : 0;
                        rightTravel = yNorm > 0 ? yNorm : 0;
                        if (leftTravel < 0.05 && zNorm < -0.12) leftTravel = -zNorm;
                        if (rightTravel < 0.05 && zNorm > 0.12) rightTravel = zNorm;
                        var btns = state.Buttons;
                        if (btns != null)
                        {
                            int n = Math.Min(btns.Length, 32);
                            for (int bi = 0; bi < n; bi++)
                            {
                                if (btns[bi]) btnMask |= 1u << bi;
                            }
                            int nHi = Math.Min(btns.Length, 64);
                            for (int bi = 32; bi < nHi; bi++)
                            {
                                if (btns[bi]) btnMaskHi |= 1u << (bi - 32);
                            }
                            int n2 = Math.Min(btns.Length, 96);
                            for (int bi = 64; bi < n2; bi++)
                            {
                                if (btns[bi]) btnMask2 |= 1u << (bi - 64);
                            }
                            int n3 = Math.Min(btns.Length, 128);
                            for (int bi = 96; bi < n3; bi++)
                            {
                                if (btns[bi]) btnMask3 |= 1u << (bi - 96);
                            }
                        }
                    }
                    catch { /* keep previous */ }

                    // ~500 Hz axis feed — Exclusive mode blocks node-hid; steer + paddles/buttons
                    if ((DateTime.UtcNow - lastAxisSend).TotalMilliseconds >= 2)
                    {
                        lastAxisSend = DateTime.UtcNow;
                        try
                        {
                            var inv = System.Globalization.CultureInfo.InvariantCulture;
                            var axisJson = Encoding.UTF8.GetBytes(
                                "{\"steer\":" + norm.ToString("0.####", inv) +
                                ",\"y\":" + yNorm.ToString("0.####", inv) +
                                ",\"z\":" + zNorm.ToString("0.####", inv) +
                                ",\"rz\":" + rzNorm.ToString("0.####", inv) +
                                ",\"s0\":" + s0Norm.ToString("0.####", inv) +
                                ",\"left\":" + leftTravel.ToString("0.####", inv) +
                                ",\"right\":" + rightTravel.ToString("0.####", inv) +
                                ",\"btns\":" + btnMask +
                                ",\"btnsHi\":" + btnMaskHi +
                                ",\"btns2\":" + btnMask2 +
                                ",\"btns3\":" + btnMask3 + "}");
                            axisUdp.Send(axisJson, axisJson.Length, axisEp);
                        }
                        catch { /* axis optional */ }
                    }

                    // MozaVI port (local change): the commands and the force feedback at their old ~64 Hz beat.
                    if (ffbClock.Elapsed.TotalMilliseconds - lastFfbPassMs < (iktMode ? IktPassMs : FfbPassMs))
                    {
                        Thread.Sleep(1);
                        continue;
                    }
                    lastFfbPassMs = ffbClock.Elapsed.TotalMilliseconds;

                    while (udp.Available > 0)
                    {
                        var data = udp.Receive(ref remote);
                        var json = Encoding.UTF8.GetString(data);
                        using var doc = JsonDocument.Parse(json);
                        var root = doc.RootElement;
                        // MozaVI port (local change): ikt's FFB model. Its commands carry "model":"ikt" and are
                        // played by IktFfb; the bridge model's commands (no "model" key) are read as before and
                        // switch back to it.
                        if (root.TryGetProperty("model", out var modelEl) &&
                            modelEl.ValueKind == JsonValueKind.String && modelEl.GetString() == "ikt")
                        {
                            IktFfb.Read(root);
                            iktMode = true;
                            lastBeat = DateTime.UtcNow;
                            continue;
                        }
                        if (iktMode)
                        {
                            iktMode = false;
                            IktFfb.Release();
                            if (lastOut != int.MinValue) lastOut = IktFfb.LastOut;
                            Console.WriteLine("[ffb-host] FFB model: bridge");
                        }
                        if (root.TryGetProperty("magnitude", out var magEl))
                        {
                            var mag = magEl.GetInt32();
                            if (mag > DiNominal) mag = DiNominal;
                            if (mag < -DiNominal) mag = -DiNominal;
                            gameMag = mag;
                        }
                        if (root.TryGetProperty("center", out var cEl) && cEl.TryGetDouble(out var c))
                        {
                            if (c < 0) c = 0;
                            if (c > 1) c = 1;
                            centerGain = c;
                        }
                        if (root.TryGetProperty("damp", out var dEl) && dEl.TryGetDouble(out var d))
                        {
                            if (d < 0) d = 0;
                            if (d > 1) d = 1;
                            dampGain = d;
                        }
                        if (root.TryGetProperty("friction", out var fEl) && fEl.TryGetDouble(out var f))
                        {
                            if (f < 0) f = 0;
                            if (f > 1) f = 1;
                            frictionGain = f;
                        }
                        if (root.TryGetProperty("inertia", out var iEl) && iEl.TryGetDouble(out var i))
                        {
                            if (i < 0) i = 0;
                            if (i > 1) i = 1;
                            inertiaGain = i;
                        }
                        lastBeat = DateTime.UtcNow;
                    }

                    // MozaVI port (local change): ikt's model plays the wheel (constant force with its soft lock
                    // and LUT, its damper, its collision jolt); the bridge stack below is skipped.
                    if (iktMode)
                    {
                        bool iktLive = (DateTime.UtcNow - lastBeat).TotalMilliseconds <= 500;
                        int iktOut = IktFfb.Output(device, norm, iktLive, CenterPolarity);
                        // keep the bridge's rim history current for a switch back
                        prevDNorm = norm - prevNorm;
                        prevNorm = norm;
                        if (lastOut == int.MinValue) lastOut = 0;
                        if (iktOut != lastOut || (DateTime.UtcNow - lastForceApply).TotalMilliseconds > 40)
                        {
                            IktFfb.LatBeforeWrite();
                            ApplyMagnitude(effect, effectParams, cf, iktOut);
                            IktFfb.LatAfterWrite();
                            lastOut = iktOut;
                            lastForceApply = DateTime.UtcNow;
                        }
                        if (!string.IsNullOrWhiteSpace(effectLogPath) &&
                            (DateTime.UtcNow - lastEffectLog).TotalMilliseconds >= 20)
                        {
                            lastEffectLog = DateTime.UtcNow;
                            AppendEffectLog(effectLogPath, IktFfb.LogRow(norm, iktOut));
                        }
                        Thread.Sleep(2);
                        continue;
                    }

                    // No fresh telemetry (GTA closed / plugin dead) — mute game + column.
                    // Otherwise friction/damper amplify DI noise → idle rim buzz.
                    bool telemLive = (DateTime.UtcNow - lastBeat).TotalMilliseconds <= 500;
                    if (!telemLive)
                    {
                        gameMag = 0;
                        centerGain = 0;
                        dampGain = 0;
                        frictionGain = 0;
                        inertiaGain = 0;
                        springSm *= 0.65;
                    }

                    // MOZA-style stack: game mag + SAT spring + damper + friction + inertia
                    // Anti-ring: soft spring through center + extra return damp (kills L/R when released).
                    double dNorm = norm - prevNorm;
                    double dAcc = dNorm - prevDNorm;
                    prevDNorm = dNorm;
                    prevNorm = norm;
                    double turnRate = Math.Abs(dNorm);
                    double absN = Math.Abs(norm);
                    double flickEase = 1.0 - Math.Min(0.28, turnRate * 14.0);
                    bool returning =
                        absN > 0.008 &&
                        Math.Sign(dNorm) != 0 &&
                        Math.Sign(dNorm) == -Math.Sign(norm);
                    // Soften through center while moving — hard notch was overshooting into L/R ring
                    double centerNotch =
                        absN < 0.1 && turnRate > 0.0025
                            ? 0.62
                            : 1.0 + (1.0 - Math.Min(1.0, absN / 0.28)) * 0.05;
                    double springTarget =
                        centerGain < 0.001
                            ? 0.0
                            : -norm * (1100 + 3800 * centerGain) * flickEase * centerNotch;
                    // Cap spring when slamming toward center (hands-off release)
                    if (returning && turnRate > 0.004)
                        springTarget *= Math.Max(0.45, 1.0 - turnRate * 18.0);
                    springSm += (springTarget - springSm) * (centerGain < 0.001 ? 0.45 : 0.12);
                    double centerDamp =
                        1.0
                        + (1.0 - Math.Min(1.0, absN / 0.16)) * 1.55
                        + (returning ? 0.95 : 0.0);
                    double dampRate = Math.Abs(dNorm) < 0.00035 ? 0.0 : dNorm;
                    double damper =
                        dampGain < 0.001
                            ? 0.0
                            : -dampRate * (1200 + 5200 * dampGain) * centerDamp;
                    // Friction: mechanical drag, but don't oppose return-to-center
                    double friction = 0;
                    if (turnRate > 0.00012 && frictionGain > 0.001)
                    {
                        friction = -Math.Sign(dNorm) * (140 + 1500 * frictionGain);
                        if (returning) friction *= 0.08;
                    }
                    double inertia =
                        Math.Abs(dAcc) < 0.0005 || inertiaGain < 0.001
                            ? 0.0
                            : -dAcc * (900 + 4200 * inertiaGain);
                    // Hands-off ring often comes from inertia fighting spring — cut on return
                    if (returning) inertia *= 0.35;
                    int mechOut = (int)Math.Round(
                        CenterPolarity * (springSm + damper + friction + inertia));
                    if (!telemLive && Math.Abs(mechOut) < 80)
                        mechOut = 0;

                    // Road grain through center; mute tiny noise. Soften game force while returning
                    // so texture does not pump energy into the spring ring.
                    double gameScale = 1.0;
                    if (absN > 0.28)
                        gameScale = Math.Max(0.7, 1.0 - (absN - 0.28) * 0.75);
                    gameScale *= 0.96 + 0.04 * flickEase;
                    if (returning)
                        gameScale *= 0.55;
                    double gameAbs = Math.Abs(gameMag);
                    double impactBypass = Math.Min(1.0, gameAbs / 1200.0);
                    if (absN < 0.04)
                        gameScale *= 0.78 + (absN / 0.04) * 0.22 + impactBypass * 0.35;
                    gameScale = Math.Min(1.0, gameScale);
                    // Textures/impacts use ForcePolarity (spring uses CenterPolarity).
                    int blendedGame = (int)Math.Round(ForcePolarity * gameMag * gameScale);
                    if (Math.Abs(blendedGame) < 80 && absN < 0.05 && gameAbs < 200)
                        blendedGame = 0;
                    int output = blendedGame + mechOut;
                    if (output > DiNominal) output = DiNominal;
                    if (output < -DiNominal) output = -DiNominal;

                    // Soft slew for cruise; wider for impacts; tighter while returning (anti-ring)
                    int maxOutStep = gameAbs > 2800 ? 5200 : gameAbs > 1000 ? 2800 : 1400;
                    if (returning) maxOutStep = Math.Min(maxOutStep, 1100);
                    if (lastOut == int.MinValue) lastOut = 0;
                    int dOut = output - lastOut;
                    if (dOut > maxOutStep) output = lastOut + maxOutStep;
                    else if (dOut < -maxOutStep) output = lastOut - maxOutStep;

                    if (output != lastOut || (DateTime.UtcNow - lastForceApply).TotalMilliseconds > 40)
                    {
                        ApplyMagnitude(effect, effectParams, cf, output);
                        lastOut = output;
                        lastForceApply = DateTime.UtcNow;
                    }

                    if (!string.IsNullOrWhiteSpace(effectLogPath) &&
                        (DateTime.UtcNow - lastEffectLog).TotalMilliseconds >= 50)
                    {
                        lastEffectLog = DateTime.UtcNow;
                        AppendEffectLog(effectLogPath, new Dictionary<string, object?>
                        {
                            ["kind"] = "host",
                            ["ts"] = DateTimeOffset.UtcNow.ToUnixTimeMilliseconds(),
                            ["iso"] = DateTime.UtcNow.ToString("o"),
                            ["norm"] = Math.Round(norm, 4),
                            ["centerGain"] = Math.Round(centerGain, 4),
                            ["dampGain"] = Math.Round(dampGain, 4),
                            ["frictionGain"] = Math.Round(frictionGain, 4),
                            ["inertiaGain"] = Math.Round(inertiaGain, 4),
                            ["springSm"] = Math.Round(springSm, 2),
                            ["damper"] = Math.Round(damper, 2),
                            ["mechOut"] = mechOut,
                            ["gameMag"] = gameMag,
                            ["output"] = output,
                            ["centerPolarity"] = CenterPolarity,
                            ["forcePolarity"] = ForcePolarity,
                        });
                    }

                    Thread.Sleep(2);
                }
                catch (SocketException)
                {
                    Thread.Sleep(2);
                }
                catch (Exception ex)
                {
                    Console.Error.WriteLine("[ffb-host] loop: " + ex.Message);
                    Thread.Sleep(50);
                }
            }
            } // using udp/axisUdp
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine("[ffb-host] fatal: " + ex);
        }
        finally
        {
            IktFfb.Dispose();  // MozaVI port (local change)
            try
            {
                if (effect != null)
                {
                    var cf = new ConstantForce { Magnitude = 0 };
                    var p = new EffectParameters { Parameters = cf };
                    effect.SetParameters(p, EffectParameterFlags.TypeSpecificParameters);
                    effect.Stop();
                }
            }
            catch { }
            try { effect?.Dispose(); } catch { }
            try { device?.Unacquire(); } catch { }
            try { device?.Dispose(); } catch { }
            try { di?.Dispose(); } catch { }
            lock (EffectLogLock)
            {
                try { EffectLogWriter?.Flush(); } catch { }
                try { EffectLogWriter?.Dispose(); } catch { }
                EffectLogWriter = null;
            }
        }
    }

    static void ApplyMagnitude(
        IDirectInputEffect effect,
        EffectParameters effectParams,
        ConstantForce cf,
        int magnitude)
    {
        cf.Magnitude = magnitude;
        effectParams.Parameters = cf;
        effect.SetParameters(effectParams, EffectParameterFlags.TypeSpecificParameters);
    }

    static readonly object EffectLogLock = new();
    static StreamWriter? EffectLogWriter;
    static DateTime lastEffectLogFlush = DateTime.MinValue;

    static void AppendEffectLog(string path, Dictionary<string, object?> row)
    {
        try
        {
            var json = System.Text.Json.JsonSerializer.Serialize(row);
            lock (EffectLogLock)
            {
                if (EffectLogWriter == null)
                {
                    EffectLogWriter = new StreamWriter(
                        new FileStream(path, FileMode.Append, FileAccess.Write, FileShare.ReadWrite),
                        Encoding.UTF8)
                    {
                        AutoFlush = false,
                    };
                }
                EffectLogWriter.WriteLine(json);
                // Flush at most ~5 Hz — AppendAllText each sample stalled the FFB loop
                if ((DateTime.UtcNow - lastEffectLogFlush).TotalMilliseconds >= 200)
                {
                    EffectLogWriter.Flush();
                    lastEffectLogFlush = DateTime.UtcNow;
                }
            }
        }
        catch
        {
            /* optional */
        }
    }

    static double ReadWheelDegrees(IDirectInputDevice8 device, double halfLockDeg)
    {
        try { device.Poll(); } catch { try { device.Acquire(); } catch { } }
        var state = device.GetCurrentState<JoystickState, RawJoystickState, JoystickUpdate>();
        double norm = (state.X - 32767.5) / 32767.5;
        if (norm > 1) norm = 1;
        if (norm < -1) norm = -1;
        return norm * halfLockDeg;
    }

    static double ReadNorm(IDirectInputDevice8 device)
    {
        try { device.Poll(); } catch { try { device.Acquire(); } catch { } }
        var state = device.GetCurrentState<JoystickState, RawJoystickState, JoystickUpdate>();
        double norm = (state.X - 32767.5) / 32767.5;
        if (norm > 1) norm = 1;
        if (norm < -1) norm = -1;
        return norm;
    }

    /// <summary>
    /// Pick DI sign so spring −norm pulls toward center (measures |norm| drop).
    /// </summary>
    static void CalibrateCenterPolarity(
        IDirectInputDevice8 device,
        IDirectInputEffect effect,
        EffectParameters effectParams,
        ConstantForce cf)
    {
        ApplyMagnitude(effect, effectParams, cf, 0);
        Thread.Sleep(60);
        double n0 = ReadNorm(device);

        // Need a little offset to measure; nudge if near dead-center
        if (Math.Abs(n0) < 0.04)
        {
            ApplyMagnitude(effect, effectParams, cf, ForcePolarity * 700);
            Thread.Sleep(140);
            ApplyMagnitude(effect, effectParams, cf, 0);
            Thread.Sleep(80);
            n0 = ReadNorm(device);
        }

        // Correct relationship: spring cmd = p*(-norm) recenters when p == ForcePolarity.
        // (Old fallback used -ForcePolarity and walked the rim off to one side.)
        if (Math.Abs(n0) < 0.025)
        {
            CenterPolarity = ForcePolarity;
            Console.WriteLine("[ffb-host] center polarity fallback=" + CenterPolarity);
            return;
        }

        int best = ForcePolarity;
        double bestScore = double.NegativeInfinity;
        foreach (int p in new[] { ForcePolarity, -ForcePolarity })
        {
            double before = Math.Abs(ReadNorm(device));
            int side = Math.Sign(ReadNorm(device));
            if (side == 0) side = 1;
            // Command "toward center" in spring math: p * (-norm)
            int cmd = (int)Math.Round(p * (-side) * 1100.0);
            if (cmd > DiNominal) cmd = DiNominal;
            if (cmd < -DiNominal) cmd = -DiNominal;
            ApplyMagnitude(effect, effectParams, cf, cmd);
            Thread.Sleep(200);
            double after = Math.Abs(ReadNorm(device));
            ApplyMagnitude(effect, effectParams, cf, 0);
            Thread.Sleep(100);
            double score = before - after;
            Console.WriteLine($"[ffb-host] center probe p={p} Δ|n|={score:0.####} ({before:0.###}→{after:0.###})");
            if (score > bestScore)
            {
                bestScore = score;
                best = p;
            }
        }

        // Noise-level scores are unreliable — trust ForcePolarity
        CenterPolarity = bestScore >= 0.012 ? best : ForcePolarity;
        // Clear only when the probe really moved the rim back and agrees with the nudge's direction.
        PolarityMeasured = ForceMeasured && bestScore >= 0.03 && best == ForcePolarity;
        Console.WriteLine($"[ffb-host] center polarity={CenterPolarity} (score={bestScore:0.####})");
    }

    /// <summary>
    /// Startup proof: −25° left, +25° right, back to start.
    /// Relative to start angle, soft force, hard ±28° travel cap (never end-stop).
    /// </summary>
    static void RunStartupAngleDemo(
        IDirectInputDevice8 device,
        IDirectInputEffect effect,
        EffectParameters effectParams,
        ConstantForce cf)
    {
        const double halfLockDeg = 450; // 900° wheel: HID ±1 = ±450°
        const double travelDeg = 25;
        const double safetyDeg = 28;

        ApplyMagnitude(effect, effectParams, cf, 0);
        Thread.Sleep(40);
        double origin = ReadWheelDegrees(device, halfLockDeg);

        // Learn force polarity with a tiny nudge (must see movement)
        ApplyMagnitude(effect, effectParams, cf, 500);
        Thread.Sleep(160);
        double after = ReadWheelDegrees(device, halfLockDeg);
        ApplyMagnitude(effect, effectParams, cf, 0);
        Thread.Sleep(80);

        double probeDelta = after - origin;
        if (Math.Abs(probeDelta) < 0.4)
        {
            Console.WriteLine("[ffb-host] startup demo skipped — wheel angle not readable");
            CenterPolarity = ForcePolarity;
            return;
        }

        // polarity: +force raised angle → +1; else −1
        ForcePolarity = Math.Sign(probeDelta);
        if (ForcePolarity == 0) ForcePolarity = 1;
        ForceMeasured = true;
        Console.WriteLine($"[ffb-host] demo polarity={ForcePolarity} origin={origin:0.0}°");

        // Near end-stop the ±25° demo is useless and polarity is often wrong
        if (Math.Abs(origin) > 120)
        {
            Console.WriteLine("[ffb-host] wheel far from center — skip travel demo, calibrate spring only");
            CalibrateCenterPolarity(device, effect, effectParams, cf);
            return;
        }

        // Undo probe nudge back near origin first
        MoveRelativeToOrigin(device, effect, effectParams, cf, origin, 0, ForcePolarity, halfLockDeg, safetyDeg);

        MoveRelativeToOrigin(device, effect, effectParams, cf, origin, -travelDeg, ForcePolarity, halfLockDeg, safetyDeg);
        Thread.Sleep(180);
        MoveRelativeToOrigin(device, effect, effectParams, cf, origin, +travelDeg, ForcePolarity, halfLockDeg, safetyDeg);
        Thread.Sleep(180);
        MoveRelativeToOrigin(device, effect, effectParams, cf, origin, 0, ForcePolarity, halfLockDeg, safetyDeg);

        CalibrateCenterPolarity(device, effect, effectParams, cf);
        Console.WriteLine("[ffb-host] startup demo done (−25° / +25° / center)");
    }

    static void MoveRelativeToOrigin(
        IDirectInputDevice8 device,
        IDirectInputEffect effect,
        EffectParameters effectParams,
        ConstantForce cf,
        double originDeg,
        double offsetDeg,
        int polarity,
        double halfLockDeg,
        double safetyDeg)
    {
        double target = originDeg + offsetDeg;
        var deadline = DateTime.UtcNow.AddMilliseconds(1100);

        while (DateTime.UtcNow < deadline)
        {
            double cur = ReadWheelDegrees(device, halfLockDeg);

            // Never allow end-stop slam
            if (Math.Abs(cur - originDeg) > safetyDeg)
            {
                ApplyMagnitude(effect, effectParams, cf, 0);
                Console.WriteLine($"[ffb-host] demo safety stop at {cur - originDeg:0.0}°");
                break;
            }

            double err = target - cur;
            if (Math.Abs(err) <= 1.5)
                break;

            // Soft P, low cap — ~25° only
            double cmd = polarity * err * 55.0;
            if (cmd > 750) cmd = 750;
            if (cmd < -750) cmd = -750;
            if (Math.Abs(cmd) < 220)
                cmd = Math.Sign(cmd) * 220;

            ApplyMagnitude(effect, effectParams, cf, (int)Math.Round(cmd));
            Thread.Sleep(10);
        }

        ApplyMagnitude(effect, effectParams, cf, 0);
    }

    /// <summary>
    /// MozaVI port (local change): ikt's force-feedback model (ikt Manual Transmission, WheelInput.cpp
    /// PlayFFBGround / WheelDirectInput), port plan batch 3 item 1. The app (electron/gta/ikt-ffb.ts) works out ikt's
    /// SAT + road detail, damper and collision from MozaVI's FFB packet about 19 times a second; this plays them at
    /// the host's loop rate the way ikt's DirectInput effects do:
    /// - constant force: the app's force, ramped over the packet interval (ikt runs at ~60 Hz), plus ikt's soft lock
    ///   from the live rim position (calculateSoftLock), clamped, then through the LUT (SetConstantForce);
    /// - ikt's "damper", which ikt creates as a DirectInput friction condition: a native friction effect, created
    ///   only once ikt's model plays; if the wheel refuses it, a friction-like force opposing the rim's motion;
    /// - collision: ikt's 200 ms square wave with a 100 ms period.
    /// Forces arrive in the steering frame (+ = right, i.e. steerSign x the axis); the spring's CenterPolarity turns
    /// them into DirectInput. Nothing here runs with the bridge model.
    /// </summary>
    static class IktFfb
    {
        static readonly Stopwatch Clock = Stopwatch.StartNew();
        /// <summary>Rim speed (axis units/s) at which the fallback friction reaches its full value.</summary>
        const double FallbackFrictionSpeed = 0.05;

        static double damper;
        /// <summary>Viscous damping from the app (force per rim range per second), against the rim's speed.</summary>
        static double visc;
        static double lockMult;
        static double gain = 1;
        static int steerSign = -1;
        static double rampFrom, rampTo, rampStartMs, rampMs = 50;
        static double collisionSeq = double.NaN;
        static double collisionStartMs = -1, collisionMag;
        static int[]? lut;
        static string lutKey = "";
        static double lutSeq;  // MozaVI port (local change): the app's lutSeq of the table held (0 = none)
        static double velSm, prevNorm, prevMs = -1;
        static IDirectInputEffect? friction;
        static EffectParameters? fricParams;
        static ConditionSet? fricSet;
        static Condition[]? fricConds;
        static bool fricTried;
        static int fricLast = int.MinValue;
        // last values, for the effect log
        static double lastTotal, lastCollision, lastVisc;
        static int lastFriction;
        public static int LastOut;

        static double Clamp(double v, double lo, double hi) => v < lo ? lo : v > hi ? hi : v;
        static double Map(double x, double x1, double x2, double y1, double y2) =>
            x2 == x1 ? y1 : (x - x1) * (y2 - y1) / (x2 - x1) + y1;

        static double Num(JsonElement root, string key, double fallback) =>
            root.TryGetProperty(key, out var e) && e.ValueKind == JsonValueKind.Number &&
            e.TryGetDouble(out var v) && double.IsFinite(v) ? v : fallback;

        static double Ramp(double nowMs)
        {
            double k = rampMs > 0 ? Clamp((nowMs - rampStartMs) / rampMs, 0, 1) : 1;
            return rampFrom + (rampTo - rampFrom) * k;
        }

        // 2026-12-17 latency probe: MozaVI's packet time (t0), the app's receive (tIn) and send (tOut), all QPC
        // microseconds mod 2^32 (MozaVI qpcNow, Node hrtime, Stopwatch here); this host's receive and its next write
        // to the wheel. A line every 10 s while ikt plays, in %TEMP%\gtamoza_ffb_latency.log.
        static uint QpcUs() => unchecked((uint)(Stopwatch.GetTimestamp() * 1000000 / Stopwatch.Frequency));
        static readonly string LatPath = Path.Combine(Path.GetTempPath(), "gtamoza_ffb_latency.log");
        static readonly double[] latSum = new double[5], latMax = new double[5];
        static int latN;
        static uint pendingT0, pendingTOut, writeStartUs;
        static bool pendingWrite;
        static long latSince = Stopwatch.GetTimestamp();
        static void LatAdd(int i, double ms) { latSum[i] += ms; if (ms > latMax[i]) latMax[i] = ms; }
        public static void LatBeforeWrite() { if (pendingWrite) writeStartUs = QpcUs(); }
        public static void LatAfterWrite()
        {
            if (!pendingWrite) return;
            pendingWrite = false;
            uint now = QpcUs();
            double total = unchecked(now - pendingT0) / 1000.0, write = unchecked(now - writeStartUs) / 1000.0;
            if (total > 1000) return;
            LatAdd(2, unchecked(writeStartUs - pendingTOut) / 1000.0);
            LatAdd(3, write);
            LatAdd(4, total + rampMs / 2);
            latN++;
            if ((Stopwatch.GetTimestamp() - latSince) * 1000 / Stopwatch.Frequency < 10000) return;
            string F(int k) => $"{latSum[k] / latN:F1} avg {latMax[k]:F1} max";
            try
            {
                File.AppendAllText(LatPath,
                    $"{DateTime.Now:HH:mm:ss} n {latN}: MozaVI->app {F(0)}; app model {F(1)}; app->host write {F(2)}; " +
                    $"wheel write {F(3)}; felt (incl. half the {rampMs:F0} ms ramp) {F(4)} ms\r\n");
            }
            catch { }
            Array.Clear(latSum); Array.Clear(latMax);
            latN = 0;
            latSince = Stopwatch.GetTimestamp();
        }

        public static void Read(JsonElement root)
        {
            double now = Clock.Elapsed.TotalMilliseconds;
            if (root.TryGetProperty("t0", out var t0El) && t0El.TryGetUInt32(out var t0) &&
                root.TryGetProperty("tIn", out var tInEl) && tInEl.TryGetUInt32(out var tIn) &&
                root.TryGetProperty("tOut", out var tOutEl) && tOutEl.TryGetUInt32(out var tOut))
            {
                uint rx = QpcUs();
                double a = unchecked(tIn - t0) / 1000.0, b = unchecked(tOut - tIn) / 1000.0, c = unchecked(rx - tOut) / 1000.0;
                if (a < 1000 && b < 1000 && c < 1000)
                {
                    // the app->host hop runs from the app's send to this host's write to the wheel (incl. its 4 ms beat)
                    pendingT0 = t0;
                    pendingTOut = tOut;
                    pendingWrite = true;
                    LatAdd(0, a); LatAdd(1, b);
                }
            }
            rampFrom = Ramp(now);
            rampTo = Clamp(Num(root, "force", 0), -40000, 40000);
            rampStartMs = now;
            // 2026-12-17: over half the packet interval (was the whole of it): ~5-10 ms less lag (user asked).
            rampMs = Clamp(Num(root, "dt", 0.052) * 1000 * 0.5, 5, 60);
            damper = Clamp(Num(root, "damper", 0), 0, 10000);
            visc = Clamp(Num(root, "visc", 0), 0, 30000);
            lockMult = Clamp(Num(root, "lockMult", 0), 0, 20);
            gain = Clamp(Num(root, "gain", 1), 0, 1);
            steerSign = Num(root, "steerSign", -1) >= 0 ? 1 : -1;
            // ikt restarts its collision effect on every frame above 5 g; the app counts those frames
            double seq = Num(root, "collisionSeq", 0);
            double col = Clamp(Num(root, "collision", 0), 0, 10000);
            if (seq != collisionSeq && col > 0)
            {
                collisionStartMs = now;
                collisionMag = col;
            }
            collisionSeq = seq;
            // MozaVI port (local change): an app that sends "lutSeq" attaches the points only when its LUT changes
            // and once a second. 0: no LUT. The same seq without points: keep the table held. A new seq without
            // points yet: keep the old table until they arrive (within a second).
            if (root.TryGetProperty("lutSeq", out var seqEl) && seqEl.ValueKind == JsonValueKind.Number)
            {
                double s = Num(root, "lutSeq", 0);
                if (s <= 0)
                {
                    if (lut != null || lutSeq != 0) Console.WriteLine("[ffb-host] ikt LUT off");
                    lut = null;
                    lutKey = "";
                    lutSeq = 0;
                }
                else if (s != lutSeq &&
                         root.TryGetProperty("lut", out var seqLutEl) && seqLutEl.ValueKind == JsonValueKind.Array)
                {
                    lutSeq = s;
                    lutKey = "";
                    lut = BuildLut(seqLutEl);
                    Console.WriteLine("[ffb-host] ikt LUT " + (lut != null ? "loaded" : "invalid, not used"));
                }
            }
            else if (root.TryGetProperty("lut", out var lutEl) && lutEl.ValueKind == JsonValueKind.Array)
            {
                string key = lutEl.GetRawText();
                if (key != lutKey)
                {
                    lutKey = key;
                    lut = BuildLut(lutEl);
                    Console.WriteLine("[ffb-host] ikt LUT " + (lut != null ? "loaded" : "invalid, not used"));
                }
            }
            else if (lut != null)
            {
                lut = null;
                lutKey = "";
                lutSeq = 0;
            }
        }

        /// <summary>ikt AssignLut: the "in|out" points (0..1) expanded to 0..10000, linear between points.</summary>
        static int[]? BuildLut(JsonElement arr)
        {
            var pts = new List<(double x, double y)>();
            foreach (var p in arr.EnumerateArray())
            {
                if (p.ValueKind != JsonValueKind.Array || p.GetArrayLength() < 2) continue;
                if (!p[0].TryGetDouble(out var x) || !p[1].TryGetDouble(out var y)) continue;
                pts.Add((Clamp(x, 0, 1), Clamp(y, 0, 1)));
            }
            if (pts.Count == 0) return null;
            pts.Sort((a, b) => a.x.CompareTo(b.x));
            var table = new int[10001];
            int j = 0;
            for (int i = 0; i <= 10000; i++)
            {
                double x = i / 10000.0;
                while (j < pts.Count - 1 && pts[j + 1].x < x) j++;
                double y;
                if (x <= pts[0].x) y = pts[0].y;
                else if (j >= pts.Count - 1) y = pts[^1].y;
                else y = Map(x, pts[j].x, pts[j + 1].x, pts[j].y, pts[j + 1].y);
                table[i] = (int)Math.Round(Clamp(y, 0, 1) * 10000);
            }
            return table;
        }

        /// <summary>One loop step: the DirectInput constant force to play (friction is set on its own effect).</summary>
        public static int Output(IDirectInputDevice8 device, double norm, bool live, int centerPolarity)
        {
            double now = Clock.Elapsed.TotalMilliseconds;
            // Rim speed, smoothed over ~30 ms (ikt averages its axis speed over a few samples)
            if (prevMs >= 0 && now > prevMs)
            {
                double dtS = (now - prevMs) / 1000.0;
                double v = (norm - prevNorm) / dtS;
                velSm += (v - velSm) * Math.Min(1.0, dtS / 0.03);
            }
            prevNorm = norm;
            prevMs = now;
            if (!live)
            {
                // No command for 500 ms (game closed, MozaVI gone): let the wheel go
                SetFriction(device, 0);
                rampFrom = rampTo = 0;
                collisionStartMs = -1;
                lastTotal = lastCollision = 0;
                lastFriction = 0;
                LastOut = 0;
                return 0;
            }

            double s = steerSign * norm;
            double vS = steerSign * velSm;
            double total = Ramp(now);
            double damp = damper;
            // ikt calculateSoftLock: past the car's lock (rim range / soft lock > 1) the force walls off towards
            // 40000 at the rim's end, and the damper is full while turning further out, 0 while turning back.
            if (lockMult > 1)
            {
                double eff = lockMult * s;
                if (eff > 1)
                {
                    damp = vS > 0 ? 10000 : 0;
                    total = Map(eff, 1, lockMult, total, -40000);
                }
                else if (eff < -1)
                {
                    damp = vS < 0 ? 10000 : 0;
                    total = Map(eff, -1, -lockMult, total, 40000);
                }
            }
            total = Clamp(total, -10000, 10000);
            if (lut != null) total = Math.Sign(total) * lut[(int)Math.Round(Math.Abs(total))];

            double col = 0;
            if (collisionStartMs >= 0)
            {
                double age = now - collisionStartMs;
                if (age < 200) col = ((int)(age / 50) % 2 == 0 ? 1 : -1) * collisionMag;
                else collisionStartMs = -1;
            }

            int fric = (int)Math.Round(Clamp(damp, 0, 10000) * gain);
            double fricForce = 0;
            if (!SetFriction(device, fric))
                fricForce = -fric * Clamp(vS / FallbackFrictionSpeed, -1, 1);

            // Viscous damper (app's highway wobble fix): against the rim's speed, at this loop's rate with no packet lag.
            // 2026-12-18: capped at 7000 (was 4000): the wobble log showed it pinned at 4000 through the big swings.
            double viscForce = Clamp(-visc * vS, -7000, 7000);
            double outS = Clamp((total + col + viscForce) * gain + fricForce, -10000, 10000);
            lastTotal = total;
            lastVisc = viscForce;
            lastCollision = col;
            lastFriction = fric;
            LastOut = (int)Math.Round(centerPolarity * steerSign * outS);
            return LastOut;
        }

        /// <summary>Sets the native friction effect's coefficient; false if the wheel has none (use the fallback).</summary>
        static bool SetFriction(IDirectInputDevice8 device, int coefficient)
        {
            if (!fricTried)
            {
                if (coefficient == 0) return true;  // nothing to play yet: do not create it before it is needed
                fricTried = true;
                try
                {
                    fricConds = new[]
                    {
                        new Condition
                        {
                            Offset = 0,
                            DeadBand = 0,
                            PositiveCoefficient = 0,
                            NegativeCoefficient = 0,
                            PositiveSaturation = DiNominal,
                            NegativeSaturation = DiNominal,
                        },
                    };
                    fricSet = new ConditionSet { Conditions = fricConds };
                    fricParams = new EffectParameters
                    {
                        Flags = EffectFlags.Cartesian | EffectFlags.ObjectOffsets,
                        Duration = int.MaxValue,
                        SamplePeriod = 0,
                        Gain = DiNominal,
                        TriggerButton = -1,
                        TriggerRepeatInterval = 0,
                        StartDelay = 0,
                    };
                    fricParams.SetAxes(new[] { 0 }, new[] { 0 });
                    fricParams.Parameters = fricSet;
                    friction = device.CreateEffect(EffectGuid.Friction, fricParams);
                    friction.Start();
                    fricLast = 0;
                    Console.WriteLine("[ffb-host] ikt model: friction effect ready");
                }
                catch (Exception ex)
                {
                    Console.Error.WriteLine("[ffb-host] ikt model: no friction effect (" + ex.Message + "), using a force");
                    try { friction?.Dispose(); } catch { }
                    friction = null;
                }
            }
            if (friction == null || fricSet == null || fricConds == null || fricParams == null) return false;
            if (coefficient == fricLast) return true;
            try
            {
                fricConds[0].PositiveCoefficient = coefficient;
                fricConds[0].NegativeCoefficient = coefficient;
                fricSet.Conditions = fricConds;
                fricParams.Parameters = fricSet;
                friction.SetParameters(fricParams, EffectParameterFlags.TypeSpecificParameters);
                fricLast = coefficient;
            }
            catch { /* device busy (re-acquire): try again next loop */ }
            return true;
        }

        /// <summary>Back to the bridge model: no friction left on the wheel.</summary>
        public static void Release()
        {
            if (friction != null && fricSet != null && fricConds != null && fricParams != null && fricLast != 0)
            {
                try
                {
                    fricConds[0].PositiveCoefficient = 0;
                    fricConds[0].NegativeCoefficient = 0;
                    fricSet.Conditions = fricConds;
                    fricParams.Parameters = fricSet;
                    friction.SetParameters(fricParams, EffectParameterFlags.TypeSpecificParameters);
                    fricLast = 0;
                }
                catch { }
            }
            rampFrom = rampTo = 0;
            collisionStartMs = -1;
            prevMs = -1;
            velSm = 0;
        }

        public static void Dispose()
        {
            try { friction?.Stop(); } catch { }
            try { friction?.Dispose(); } catch { }
            friction = null;
        }

        public static Dictionary<string, object?> LogRow(double norm, int output) => new()
        {
            ["kind"] = "host_ikt",
            ["ts"] = DateTimeOffset.UtcNow.ToUnixTimeMilliseconds(),
            ["iso"] = DateTime.UtcNow.ToString("o"),
            ["norm"] = Math.Round(norm, 4),
            ["force"] = Math.Round(lastTotal, 1),
            ["collision"] = Math.Round(lastCollision, 1),
            ["friction"] = lastFriction,
            ["nativeFriction"] = friction != null,
            ["lockMult"] = Math.Round(lockMult, 3),
            ["gain"] = Math.Round(gain, 3),
            ["lut"] = lut != null,
            ["output"] = output,
            ["vel"] = Math.Round(velSm, 3),
            ["visc"] = Math.Round(visc, 0),
            ["viscForce"] = Math.Round(lastVisc, 1),
        };
    }

    sealed class HiddenForm : Form
    {
        public HiddenForm()
        {
            FormBorderStyle = FormBorderStyle.FixedToolWindow;
            ShowInTaskbar = false;
            Size = new Size(1, 1);
            StartPosition = FormStartPosition.Manual;
            Location = new Point(-32000, -32000);
            Text = "GTAMOZA FFB Host";
        }
    }
}
