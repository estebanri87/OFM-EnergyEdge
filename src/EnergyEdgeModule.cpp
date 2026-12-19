#include "EnergyEdgeModule.h"
#include "BaseMeterChannel.h"
#include "KElectricChannel.h"
#include "SDM630Channel.h"
#include "SolarEdgeChannel.h"
#include "VirtualSwitchChannel.h"
#include "NetworkModule.h"
#include "knxprod.h"
#include <ArduinoJson.h>
#include <string.h>
#include <math.h>

EnergyEdgeModule::EnergyEdgeModule()
    : EEXChannelOwnerModule(EEX_ChannelCount)
{
}

const std::string EnergyEdgeModule::name()
{
    return "EnergyEdge";
}

const std::string EnergyEdgeModule::version()
{
#ifdef MODULE_EnergyEdgeModule_Version
    return MODULE_EnergyEdgeModule_Version;
#else
    return "";
#endif
}

OpenKNX::Channel* EnergyEdgeModule::createChannel(uint8_t _channelIndex /* used in macros, do not rename */)
{
    // Nur aktivierte, nicht suspendierte Kanäle anlegen. Deaktivierte Kanäle sind in der ETS nicht sichtbar und
    // haben deshalb keine gültige Konfiguration (Unit-ID 0). Sie dürfen keinen Modbus-Worker
    // registrieren - Unit-ID 0 ist in Modbus Broadcast/ungültig.
    if (ParamEEX_CHCategory == EEX_CAT_DISABLED || ParamEEX_CHSuspended)
        return nullptr;

    // Kategorie bestimmt Kanalklasse/Richtung.
    if (ParamEEX_CHCategory == EEX_CAT_SWITCH)
        return new VirtualSwitchChannel(_channelIndex); // Schalter/Virtual Switch: EX.1 -> KNX
    if (ParamEEX_CHCategory == EEX_CAT_INVERTER)
        return new SolarEdgeChannel(_channelIndex);     // Wechselrichter -> SunSpec

    // Verbraucher-Zähler: KElectric (0) oder SDM630 (1).
    if (ParamEEX_CHConsumerProfile == 1)
        return new SDM630Channel(_channelIndex);
    return new KElectricChannel(_channelIndex);
}

BaseMeterChannel* EnergyEdgeModule::meterAt(uint8_t _channelIndex /* used in macros, do not rename */)
{
    if (ParamEEX_CHCategory == EEX_CAT_SWITCH)
        return nullptr; // Schalter -> kein Modbus-Zähler
    return static_cast<BaseMeterChannel*>(getChannel(_channelIndex));
}

VirtualSwitchChannel* EnergyEdgeModule::switchAt(uint8_t _channelIndex /* used in macros, do not rename */)
{
    if (ParamEEX_CHCategory != EEX_CAT_SWITCH)
        return nullptr;
    return static_cast<VirtualSwitchChannel*>(getChannel(_channelIndex));
}

void EnergyEdgeModule::setup()
{
    EEXChannelOwnerModule::setup(); // creates + sets up channels

    _meters.clear();
    _switches.clear();
    _portWatch.clear();
    for (uint8_t i = 0; i < getNumberOfChannels(); i++)
    {
        if (auto* m = meterAt(i))
        {
            _meters.push_back(m);
            bool known = false;
            for (auto& pw : _portWatch)
                known = known || (pw.port == m->port());
            if (!known)
                _portWatch.push_back({m->port(), 0, 0});
        }
        else if (auto* s = switchAt(i))
            _switches.push_back(s);
    }
    logInfoP("EnergyEdge: %d meter, %d switch channel(s)", (int)_meters.size(), (int)_switches.size());
#if defined(OPENKNX_WEBSERVER) && defined(ARDUINO_ARCH_ESP32)
    _webPage.setup();
#endif
}

void EnergyEdgeModule::loop()
{
    EEXChannelOwnerModule::loop(); // drives channel loops (energy integration etc.)

    // Modbus-Server erst starten, wenn das Netzwerk steht (einmalig).
    if (!_server.started() && openknxNetwork.established() && !_meters.empty())
    {
        // Upcast auf die KNX-freie Schnittstelle (BaseMeterChannel -> ModbusSource).
        std::vector<ModbusSource*> sources(_meters.begin(), _meters.end());
        _server.start(sources.data(), (uint8_t)sources.size());
    }

#ifdef OPENKNX_WEBCLIENT
    pollEx1Api();
#endif

    updateStatusKos();
    checkServerWatchdog();
#if defined(OPENKNX_WEBSERVER) && defined(ARDUINO_ARCH_ESP32)
    _webPage.loop();
#endif
}

void EnergyEdgeModule::checkServerWatchdog()
{
    // Länger als das Leerlauf-Timeout des Servers (60 s): nach dieser Stille gibt es keine
    // lebende Verbindung mehr, deren Callback mit dem Neustart kollidieren könnte.
    const uint32_t SILENCE_MS = 180000;
    const uint8_t RESTARTS_BEFORE_REBOOT = 3;

    if (!_server.started() || !openknxNetwork.established() || !delayCheck(_lastWatchdogMs, 10000))
        return;
    _lastWatchdogMs = millis();

    for (auto& pw : _portWatch)
    {
        bool seen = false;
        uint32_t age = UINT32_MAX;
        for (auto* m : _meters)
        {
            uint32_t last = m->lastRequestMs(); // vor millis() lesen (Worker läuft parallel)
            if (m->port() != pw.port || last == 0)
                continue;
            seen = true;
            uint32_t a = millis() - last;
            if (a < age)
                age = a;
        }
        if (!seen)
            continue; // EX.1 hat seit dem Start nie gelesen -> nichts zu heilen
        if (age < SILENCE_MS)
        {
            pw.restarts = 0;
            continue;
        }
        if (pw.restarts > 0 && !delayCheck(pw.lastRestartMs, SILENCE_MS))
            continue; // dem letzten Neustart Zeit geben

        if (pw.restarts >= RESTARTS_BEFORE_REBOOT && (bool)ParamEEX_ModbusRestartDevice)
        {
            logErrorP("EnergyEdge: Port %d trotz %d Server-Neustarts ohne Abfrage -> Geraeteneustart",
                      pw.port, pw.restarts);
            openknx.restart(); // sichert vorher den Flash (SolarEdge-Zähler)
        }

        logErrorP("EnergyEdge: seit %lu s keine Modbus-Abfrage auf Port %d -> Server-Neustart",
                  (unsigned long)(age / 1000), pw.port);
        _server.restart(pw.port);
        pw.lastRestartMs = millis();
        if (pw.restarts < 255)
            pw.restarts++;
    }
}

void EnergyEdgeModule::updateStatusKos()
{
    const uint32_t WATCHDOG_MS = 30000; // "aktiv", solange innerhalb 30 s eine Abfrage kam
    uint32_t now = millis();
    bool anyRecent = false;

    for (uint8_t i = 0; i < getNumberOfChannels(); i++)
    {
        uint8_t _channelIndex = i; // für Param-/KO-Makros
        auto* m = meterAt(i);
        if (!m)
            continue;

        // Neue Modbus-Abfrage dieses Kanals -> Zeitstempel senden (falls KO aktiviert).
        if (m->consumeRequestSeen())
        {
            if ((bool)ParamEEX_CHShowLastQuery && openknx.time.isValid())
            {
                struct tm t;
                openknx.time.getLocalTime().toTm(t);
                KoEEX_CHLetzteAbfrage.value(t, DPT_DateTime);
            }
        }
        if (m->lastRequestMs() != 0 && (now - m->lastRequestMs()) < WATCHDOG_MS)
            anyRecent = true;
    }

    // Global: "EX.1 liest aktiv" (Modbus). Nur senden, wenn das KO verwendet wird.
    if ((bool)ParamEEX_ShowModbusActive && (!_statusSent || anyRecent != _lastModbusActive))
    {
        _lastModbusActive = anyRecent;
        KoEEX_ModbusActive.value(anyRecent, DPT_Switch);
    }
    // Global: "EX.1-API erreichbar" (nur relevant, wenn Schalter-Kanäle oder Messwerte den
    // EX.1 pollen).
    bool apiUsed = !_switches.empty();
#ifdef OPENKNX_WEBCLIENT
    apiUsed = apiUsed || measurementsEnabled();
#endif
    if ((bool)ParamEEX_ShowApiReachable && apiUsed &&
        (!_statusSent || _apiReachable != _lastApiReachable))
    {
        _lastApiReachable = _apiReachable;
        KoEEX_ApiReachable.value(_apiReachable, DPT_Switch);
    }
    _statusSent = true;
}

void EnergyEdgeModule::showHelp()
{
    openknx.console.printHelpLine("eex", "EnergyEdge: Status + welche Modbus-Register der EX.1 je Kanal liest");
    openknx.console.printHelpLine("eexprobe", "EnergyEdge: KElectric-Energieregister-Sentinel an/aus (Bezug/Einspeisung finden)");
}

bool EnergyEdgeModule::processCommand(const std::string cmd, bool diagnoseKo)
{
    if (cmd == "eexprobe")
    {
        bool on = !KElectricChannel::energyProbe();
        KElectricChannel::setEnergyProbe(on);
        logInfoP("EnergyEdge: Energieregister-Sentinel %s. Angezeigte MWh im EX.1 mal 100 "
                 "nehmen und binaer lesen: 1=4131/4173, 2=4133/4175, 4=4135/4177, "
                 "8=4137/4179, 16=4139/4181, 32=4141/4183, 64=4143/4185, 128=4145/4187, "
                 "256=4147/4189, 512=4149/4191 (Bezug=Block 4131, Einspeisung=Block 4173).",
                 on ? "AN" : "AUS");
        return true;
    }
    if (cmd != "eex")
        return false;

    logInfoP("EnergyEdge: %d meters, %d switches, server %s, free heap %d (min %d)", (int)_meters.size(),
             (int)_switches.size(), _server.started() ? "running" : "not started",
             (int)freeMemory(), (int)openknx.common.freeMemoryMin());
    for (auto& pw : _portWatch)
        logInfoP("  port %d: %d Verbindung(en), %d Server-Neustart(s) in Folge", pw.port,
                 (int)_server.activeClients(pw.port), pw.restarts);
    for (auto* ch : _meters)
    {
        if (ch->lastRequestMs() == 0)
            logInfoP("  unit %d fc %d port %d -> %.1f W, noch keine Abfrage", ch->unitId(),
                     ch->functionCode(), ch->port(), ch->currentWatt());
        else
            logInfoP("  unit %d fc %d port %d -> %.1f W, letzte Abfrage vor %lu s", ch->unitId(),
                     ch->functionCode(), ch->port(), ch->currentWatt(),
                     (unsigned long)((millis() - ch->lastRequestMs()) / 1000));
        for (uint8_t i = 0; i < ch->reqLogCount(); i++)
            logInfoP("      EX.1 liest: addr %d cnt %d", ch->reqLogAddr(i), ch->reqLogWords(i));
    }
    return true;
}

void EnergyEdgeModule::webStatus(EnergyEdgeStatus& status)
{
    status.serverStarted = _server.started();
    status.apiPolled = false;
#ifdef OPENKNX_WEBCLIENT
    // Dieselben Bedingungen wie in pollEx1Api().
    const char* ip = (const char*)ParamEEX_EX1ApiIp;
    status.apiPolled = (!_switches.empty() || measurementsEnabled()) &&
                       ParamEEX_SwitchPollInterval != 0 && ip && ip[0];
#endif
    status.apiReachable = _apiReachable;
    status.pointUpdatedMs = _pointUpdatedMs;
    status.pvW = _pointPvW;
    status.consW = _pointConsW;
    status.batChargeW = _pointBatChargeW;
    status.batDischargeW = _pointBatDischargeW;
    status.soc = _pointSoc;
}

EnergyEdgePortStatus EnergyEdgeModule::portStatus(uint8_t index)
{
    const PortWatch& pw = _portWatch[index];
    return {pw.port, _server.activeClients(pw.port), pw.restarts};
}

uint16_t EnergyEdgeModule::flashSize()
{
    return 1 + (EEX_ChannelCount * EEX_FLASH_SLOT_SIZE); // version byte + per-channel slot
}

void EnergyEdgeModule::writeFlash()
{
    openknx.flash.writeByte(1); // version
    for (uint8_t i = 0; i < EEX_ChannelCount; i++)
    {
        uint8_t slot[EEX_FLASH_SLOT_SIZE] = {0};
        auto* ch = meterAt(i);
        if (ch != nullptr && ch->hasFlashState())
            ch->saveFlashState(slot);
        for (uint8_t b = 0; b < EEX_FLASH_SLOT_SIZE; b++)
            openknx.flash.writeByte(slot[b]);
    }
}

void EnergyEdgeModule::readFlash(const uint8_t* data, const uint16_t size)
{
    if (size == 0)
        return;
    uint8_t version = openknx.flash.readByte();
    if (version != 1)
    {
        logDebugP("EnergyEdge: unknown flash version %d", version);
        return;
    }
    uint8_t stored = (uint8_t)((size - 1) / EEX_FLASH_SLOT_SIZE);
    uint8_t count = (stored < EEX_ChannelCount) ? stored : EEX_ChannelCount;
    for (uint8_t i = 0; i < count; i++)
    {
        uint8_t slot[EEX_FLASH_SLOT_SIZE];
        for (uint8_t b = 0; b < EEX_FLASH_SLOT_SIZE; b++)
            slot[b] = openknx.flash.readByte();
        auto* ch = meterAt(i);
        if (ch != nullptr && ch->hasFlashState())
            ch->loadFlashState(slot);
    }
}

#ifdef OPENKNX_WEBCLIENT
#include "OpenKNX/Network/Webclient/Handler.h"

bool EnergyEdgeModule::measurementsEnabled()
{
    return (bool)ParamEEX_MvPvEnable || (bool)ParamEEX_MvConsEnable ||
           (bool)ParamEEX_MvBatEnable || (bool)ParamEEX_MvSocEnable ||
           (bool)ParamEEX_MvGridEnable || (bool)ParamEEX_MvDevPowerEnable ||
           (bool)ParamEEX_MvDevTempEnable || (bool)ParamEEX_MvDevFaultEnable;
}

void EnergyEdgeModule::pollEx1Api()
{
    // Der /v2/point-Poll bedient Virtual-Switch-Ausgänge UND die EX.1-Messwerte.
    if (_switches.empty() && !measurementsEnabled())
        return;
    uint16_t interval = ParamEEX_SwitchPollInterval; // Sekunden, 0 = aus
    if (interval == 0 || !openknxNetwork.established())
        return;

    uint32_t now = millis();
    if (_lastSwitchPollMs != 0 && (now - _lastSwitchPollMs) < (uint32_t)interval * 1000UL)
        return;
    _lastSwitchPollMs = now;

    const char* ip = (const char*)ParamEEX_EX1ApiIp;
    if (!ip || !ip[0])
        return;

    // Protokoll per ETS. Der EX.1 bedient HTTP (Port 80) und HTTPS parallel. HTTPS nimmt er
    // jedoch nur mit TLS 1.3 an - das beherrschen weder BearSSL (RP2040) noch das
    // vorkompilierte mbedTLS (ESP32). Praktisch nutzbar ist daher derzeit nur HTTP.
    bool useHttps = (ParamEEX_EX1ApiProtocol == 1);
    std::string url = useHttps ? "https://" : "http://";
    url += ip;
    url += "/v2/point";

    auto req = openknxNetwork.webclient.get(url);
    req.maxBodySize(4096);

    // Ist im Installateur-Portal ein API-Key hinterlegt, verlangt der EX.1 ihn im Header
    // "x-api-key" - bei HTTP und HTTPS (Bearer/Authorization werden mit 401 abgewiesen).
    // Leerer Key = ohne Auth.
    const char* apiKey = (const char*)ParamEEX_EX1ApiKey;
    if (apiKey && apiKey[0])
        req.header("x-api-key", apiKey);

    req.onDone([this](const OpenKNX::Network::Webclient::Response& res) {
           _apiReachable = res.success();
           if (res.success())
               processPointResponse(res.body());
           else
               logDebugP("EnergyEdge: /v2/point-Poll fehlgeschlagen (status %d)", res.status());
       })
        .send();
}

// Sendet einen Messwert bei Überschreiten der Änderungsschwelle und/oder zyklisch.
// threshold==0 -> keine Änderungssendung; cyclicMs==0 -> nicht zyklisch; beide 0 -> nie.
void EnergyEdgeModule::sendMeasurement(MvState& st, bool enabled, uint8_t changeMode, float threshold,
                                       uint32_t cyclicMs, float value, GroupObject& ko, const Dpt& dpt)
{
    if (!enabled)
        return;

    bool send = false;
    if (threshold != 0.0f)
    {
        // absolut: |neu-alt|; relativ: %-Abweichung vom letzten Wert (SoC: %-Punkte vs. %-vom-Wert).
        float delta;
        if (changeMode == 1 && st.lastSent != 0.0f)
            delta = fabsf(value - st.lastSent) / fabsf(st.lastSent) * 100.0f;
        else
            delta = fabsf(value - st.lastSent);
        if (!st.sent || delta >= threshold)
            send = true;
    }
    if (cyclicMs != 0 && (!st.sent || delayCheck(st.lastSend, cyclicMs)))
        send = true;

    if (send)
    {
        ko.value(value, dpt);
        st.lastSent = value;
        st.lastSend = millis();
        st.sent = true;
    }
}

void EnergyEdgeModule::processPointResponse(const std::string& body)
{
    JsonDocument doc;
    if (deserializeJson(doc, body))
    {
        logDebugP("EnergyEdge: /v2/point JSON-Parse-Fehler");
        return;
    }

    // Rohwerte für die Statusseite merken (unabhängig davon, welche Messwerte auf KNX gehen).
    _pointPvW = doc["pW"] | 0.0f;
    _pointConsW = doc["cW"] | 0.0f;
    _pointBatChargeW = doc["bcW"] | 0.0f;
    _pointBatDischargeW = doc["bdW"] | 0.0f;
    _pointSoc = doc["soc"] | 0.0f;
    _pointUpdatedMs = millis();

    // --- EX.1 Messwerte (Top-Level-Aggregate der Solar-Manager-API) ---
    if (measurementsEnabled())
    {
        float pW = doc["pW"] | 0.0f;   // PV-Produktion (W)
        float cW = doc["cW"] | 0.0f;   // Verbrauch (W)
        float bcW = doc["bcW"] | 0.0f; // Batterie laden (W)
        float bdW = doc["bdW"] | 0.0f; // Batterie entladen (W)
        float soc = doc["soc"] | 0.0f; // Batterie-Ladezustand (%)
        float bat = bdW - bcW;         // Entladen positiv, Laden negativ

        sendMeasurement(_mvPv, ParamEEX_MvPvEnable, ParamEEX_MvPvChangeMode, ParamEEX_MvPvThreshold,
                        ParamEEX_MvPvDelayTimeMS, pW, KoEEX_PvPower, DPT_Value_Power);
        sendMeasurement(_mvCons, ParamEEX_MvConsEnable, ParamEEX_MvConsChangeMode, ParamEEX_MvConsThreshold,
                        ParamEEX_MvConsDelayTimeMS, cW, KoEEX_Consumption, DPT_Value_Power);
        sendMeasurement(_mvBat, ParamEEX_MvBatEnable, ParamEEX_MvBatChangeMode, ParamEEX_MvBatThreshold,
                        ParamEEX_MvBatDelayTimeMS, bat, KoEEX_BatteryPower, DPT_Value_Power);
        // Netzleistung: die API liefert kein iW/eW - der Wert folgt aus der Energiebilanz
        // (Bezug positiv, Einspeisung negativ) und deckt sich mit dem Netzzähler-Gerät.
        float gridW = cW - pW + bcW - bdW;
        sendMeasurement(_mvGrid, ParamEEX_MvGridEnable, ParamEEX_MvGridChangeMode, ParamEEX_MvGridThreshold,
                        ParamEEX_MvGridDelayTimeMS, gridW, KoEEX_GridPower, DPT_Value_Power);

        // Tageszähler und Eigenverbrauch/Autarkie (pWh/cWh/eWh/iWh/scWh/cPvWh) wurden entfernt:
        // am Gerät verifiziert, dass diese Felder nicht monoton sind (springen auch abwärts,
        // cPvWh spiegelt immer exakt cWh) - keine belastbare Datenquelle für Tageswerte.

        sendMeasurement(_mvSoc, ParamEEX_MvSocEnable, ParamEEX_MvSocChangeMode, (float)ParamEEX_MvSocThreshold,
                        ParamEEX_MvSocDelayTimeMS, soc, KoEEX_BatterySoc, DPT_Scaling);
    }

    // --- devices-Array: Gerätewerte + Virtual-Switch-Zustände ---
    JsonArray arr;
    if (doc["devices"].is<JsonArray>())
        arr = doc["devices"].as<JsonArray>();
    else if (doc.is<JsonArray>())
        arr = doc.as<JsonArray>();
    else
        return;

    // Gerätewerte: je Wert eine eigene _id, da sie von unterschiedlichen Geräten kommen
    // können (Temperatur vom Speicher, Leistung vom Netzzähler). Leere ID -> Wert aus.
    if (ParamEEX_MvDevPowerEnable)
    {
        const char* wantId = (const char*)ParamEEX_MvDevPowerId;
        if (wantId && wantId[0])
            for (JsonObject dev : arr)
            {
                const char* id = dev["_id"];
                if (id && strcmp(id, wantId) == 0 && !dev["power"].isNull())
                {
                    sendMeasurement(_mvDevPower, true, ParamEEX_MvDevPowerChangeMode,
                                    ParamEEX_MvDevPowerThreshold, ParamEEX_MvDevPowerDelayTimeMS,
                                    dev["power"] | 0.0f, KoEEX_DevicePower, DPT_Value_Power);
                    break;
                }
            }
    }
    if (ParamEEX_MvDevTempEnable)
    {
        const char* wantId = (const char*)ParamEEX_MvDevTempId;
        if (wantId && wantId[0])
            for (JsonObject dev : arr)
            {
                const char* id = dev["_id"];
                if (id && strcmp(id, wantId) == 0 && !dev["temperature"].isNull())
                {
                    sendMeasurement(_mvDevTemp, true, 0, ParamEEX_MvDevTempThreshold,
                                    ParamEEX_MvDevTempDelayTimeMS, dev["temperature"] | 0.0f,
                                    KoEEX_DeviceTemp, DPT_Value_Temp);
                    break;
                }
            }
    }
    if (ParamEEX_MvDevFaultEnable)
    {
        const char* wantId = (const char*)ParamEEX_MvDevFaultId;
        if (wantId && wantId[0])
            for (JsonObject dev : arr)
            {
                const char* id = dev["_id"];
                if (id && strcmp(id, wantId) == 0)
                {
                    const char* sig = dev["signal"];
                    // Alles außer "connected" gilt als Störung.
                    bool fault = !(sig && strcmp(sig, "connected") == 0);
                    if (!_devFaultSent || fault != _devFault)
                    {
                        _devFault = fault;
                        _devFaultSent = true;
                        KoEEX_DeviceFault.value(fault, DPT_Alarm);
                    }
                    break;
                }
            }
    }

    if (_switches.empty())
        return;

    for (auto* sw : _switches)
    {
        bool found = false, state = false;
        for (JsonObject dev : arr)
        {
            if (dev["switchState"].isNull())
                continue; // nur Schalt-Elemente haben switchState
            int s = dev["switchState"] | 0;
            const char* id = dev["_id"];
            if (sw->hasDeviceId())
            {
                if (id && strcmp(id, sw->deviceId()) == 0)
                {
                    state = (s != 0);
                    found = true;
                    break;
                }
            }
            else
            {
                state = (s != 0); // keine ID konfiguriert -> einziges Switch-Element
                found = true;
                break;
            }
        }
        if (found)
            sw->applySwitchState(state);
    }
}
#endif // OPENKNX_WEBCLIENT
