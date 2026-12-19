#pragma once
#if defined(OPENKNX_WEBSERVER) && defined(ARDUINO_ARCH_ESP32)
#include <cstddef>
#include <cstdint>
#include <vector>

class EnergyEdgeModule;

namespace OpenKNX
{
    namespace Network
    {
        class WebRequest;
        class WebResponse;
    } // namespace Network
} // namespace OpenKNX

// Statusseite /eex im WebInterface von OFM-Network: EX.1-API, Modbus-Server, Zähler und
// Virtuelle Schalter. Nur Anzeige. Live-Daten gehen über den gemeinsamen UI-Socket
// (Schlüssel "eex").
class EnergyEdgeWebPage
{
  public:
    explicit EnergyEdgeWebPage(EnergyEdgeModule& module)
        : _module(module) {}

    void setup();
    // Vom Modul-loop() aufgerufen: sendet geänderte Zeilen an offene Seiten.
    void loop();

  private:
    void handleStatus(OpenKNX::Network::WebRequest& req, OpenKNX::Network::WebResponse& res);

    EnergyEdgeModule& _module;
    std::vector<size_t> _sentHash; // je Zeile der Hash des zuletzt gesendeten JSON
    uint32_t _lastSentMs = 0;
    volatile bool _sendAll = false;
};

#endif
