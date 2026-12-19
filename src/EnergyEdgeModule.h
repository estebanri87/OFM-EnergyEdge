#pragma once
#include "OpenKNX.h"
#include "ChannelOwnerModule.h"
#include "EnergyEdgeServer.h"
#include "EnergyEdgeWebPage.h"
#include <vector>

class BaseMeterChannel;
class VirtualSwitchChannel;

// Modulzustand für die Statusseite (EnergyEdgeWebPage). Leistungen in W, wie von
// /v2/point geliefert (Laden und Entladen getrennt, beide positiv).
struct EnergyEdgeStatus
{
    bool serverStarted;      // Modbus-Server läuft
    bool apiPolled;          // /v2/point wird abgefragt (Schalter oder Messwerte, IP, Intervall)
    bool apiReachable;       // letzte Abfrage erfolgreich
    uint32_t pointUpdatedMs; // millis() der letzten ausgewerteten Antwort, 0 = noch keine
    float pvW;
    float consW;
    float batChargeW;
    float batDischargeW;
    float soc; // %
};

struct EnergyEdgePortStatus
{
    uint16_t port;
    uint16_t clients; // aktive TCP-Verbindungen
    uint8_t restarts; // erfolglose Server-Neustarts in Folge
};

// KNX <-> ABB Energy Edge EX.1 bridge. Metering direction (KNX -> Modbus) via emulated
// Modbus meters (KElectric / SDM630 / SolarEdge); switching direction (EX.1 -> KNX) via
// the Virtual-Switch channel (poll /v2/point -> KNX actuator).
class EnergyEdgeModule : public EEXChannelOwnerModule
{
    EnergyEdgeServer _server;
    std::vector<BaseMeterChannel*> _meters;
    std::vector<VirtualSwitchChannel*> _switches;

    // Category-safe accessors (getChannel() returns the polymorphic base; a Schalter
    // channel is a VirtualSwitchChannel, not a BaseMeterChannel).
    BaseMeterChannel* meterAt(uint8_t channelIndex);
    VirtualSwitchChannel* switchAt(uint8_t channelIndex);

    // EX.1-API-Poll (EX.1 -> KNX): GET /v2/point, treibt Virtual-Switch-Ausgänge und die
    // EX.1-Messwerte. Ein Request je Intervall für Schalter + Messwerte.
    uint32_t _lastSwitchPollMs = 0;
    void pollEx1Api();
    void processPointResponse(const std::string& body);
    // Zuletzt gelesene Rohwerte aus /v2/point, nur für die Statusseite.
    float _pointPvW = 0.0f, _pointConsW = 0.0f, _pointBatChargeW = 0.0f, _pointBatDischargeW = 0.0f,
          _pointSoc = 0.0f;
    uint32_t _pointUpdatedMs = 0; // 0 = noch keine Antwort ausgewertet

    // EX.1 Messwerte (API -> KNX): send-on-change (Hysterese) + zyklisch, je Wert.
    struct MvState
    {
        float lastSent = 0.0f;
        uint32_t lastSend = 0;
        bool sent = false;
    };
    MvState _mvPv, _mvCons, _mvBat, _mvSoc;
    // Netzleistung (abgeleitet), Energiezähler und Quoten.
    MvState _mvGrid;
    // Gerätewerte aus devices[] (Zuordnung über die je Wert konfigurierte _id).
    MvState _mvDevPower, _mvDevTemp;
    bool _devFault = false;
    bool _devFaultSent = false;
    bool measurementsEnabled();
    void sendMeasurement(MvState& st, bool enabled, uint8_t changeMode, float threshold,
                         uint32_t cyclicMs, float value, GroupObject& ko, const Dpt& dpt);

    // Status-KOs (send-on-change): global "EX.1 liest aktiv" / "EX.1-API erreichbar",
    // per-channel "Letzte Abfrage" (DPT 19.001).
    bool _apiReachable = false;
    bool _lastModbusActive = false;
    bool _lastApiReachable = false;
    bool _statusSent = false;
    void updateStatusKos();

    // Selbstheilung: liest der EX.1 auf einem Port nicht mehr, obwohl er es seit dem Start
    // schon getan hat, wird der Modbus-Server dieses Ports neu gestartet.
    struct PortWatch
    {
        uint16_t port;
        uint32_t lastRestartMs;
        uint8_t restarts; // erfolglose Server-Neustarts in Folge
    };
    std::vector<PortWatch> _portWatch;
    uint32_t _lastWatchdogMs = 0;
    void checkServerWatchdog();

#if defined(OPENKNX_WEBSERVER) && defined(ARDUINO_ARCH_ESP32)
    EnergyEdgeWebPage _webPage{*this};
#endif

  public:
    EnergyEdgeModule();

    const std::string name() override;
    const std::string version() override;

    OpenKNX::Channel* createChannel(uint8_t _channelIndex /* used in macros, do not rename */) override;

    void setup() override;
    void loop() override;

    void showHelp() override;
    bool processCommand(const std::string cmd, bool diagnoseKo) override;

    // Zustand für die Statusseite. Nur aus dem Haupt-Loop aufrufen.
    void webStatus(EnergyEdgeStatus& status);
    uint8_t portCount() const { return (uint8_t)_portWatch.size(); }
    EnergyEdgePortStatus portStatus(uint8_t index);
    const std::vector<BaseMeterChannel*>& meters() const { return _meters; }
    const std::vector<VirtualSwitchChannel*>& switches() const { return _switches; }

    // Flash persistence for the SolarEdge lifetime energy counter.
    uint16_t flashSize() override;
    void writeFlash() override;
    void readFlash(const uint8_t* data, const uint16_t size) override;
};

extern EnergyEdgeModule openknxEnergyEdgeModule;
