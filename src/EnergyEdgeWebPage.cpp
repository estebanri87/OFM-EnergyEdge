#if defined(OPENKNX_WEBSERVER) && defined(ARDUINO_ARCH_ESP32)

#include "EnergyEdgeWebPage.h"
#include "BaseMeterChannel.h"
#include "EnergyEdgeModule.h"
#include "NetworkModule.h"
#include "OpenKNX/Charset.hpp"
#include "OpenKNX/Network/Webserver/WebRequest.h"
#include "OpenKNX/Network/Webserver/WebResponse.h"
#include "OpenKNX/Network/Webserver/Webserver.h"
#include "VirtualSwitchChannel.h"
#include <functional>
#include <math.h>
#include <string.h>
#include <string>

using namespace OpenKNX::Network;

namespace
{
    // Anzahl der festen Zeilen im Abschnitt "EX.1" (Reihenfolge wie in buildRows()).
    const size_t EX1_ROWS = 7;
    const char* const EX1_LABELS[EX1_ROWS] = {"API", "PV-Leistung", "Verbrauch", "Batterie", "Ladezustand (SOC)",
                                              "Netz", "Stand der Werte"};

    std::string htmlEscape(const std::string& s)
    {
        std::string r;
        r.reserve(s.size());
        for (char c : s)
        {
            switch (c)
            {
                case '&': r += "&amp;"; break;
                case '<': r += "&lt;"; break;
                case '>': r += "&gt;"; break;
                case '"': r += "&quot;"; break;
                case '\'': r += "&#39;"; break;
                default: r += c; break;
            }
        }
        return r;
    }

    std::string jsonEscape(const std::string& s)
    {
        std::string r;
        r.reserve(s.size());
        for (char c : s)
        {
            if (c == '"' || c == '\\') r += '\\';
            if ((uint8_t)c < 0x20) continue; // Steuerzeichen haben in der Anzeige nichts verloren
            r += c;
        }
        return r;
    }

    // Beschreibung des Kanals aus der ETS (ISO-8859-15) -> UTF-8
    std::string channelName(uint8_t channelIndex)
    {
        const char* s = (const char* )knx.paramData(EEX_ParamBlockOffset + channelIndex * EEX_ParamBlockSize + EEX_ChannelName);
        std::string r;
        OpenKNX::Charset::encodeUtf8(r, s, strnlen(s, EEX_ChannelNameLength));
        return r;
    }

    // Eine Zelle, die sich im Betrieb ändert. Dieselben Texte gehen als HTML in die Seite
    // und als JSON über den UI-Socket. cls: CSS-Klasse aus base.css oder nullptr. Eine Zelle
    // hat entweder immer eine Klasse oder nie (das Skript der Seite löscht keine Klasse).
    struct Cell
    {
        const char* key;
        std::string text;
        const char* cls;
    };

    struct Row
    {
        std::string id;
        std::vector<Cell> cells;
    };

    std::string wattText(float watt)
    {
        return std::to_string(lroundf(watt)) + " W";
    }

    std::string kwhText(float kwh)
    {
        char buffer[24];
        snprintf(buffer, sizeof(buffer), "%.2f kWh", kwh);
        return buffer;
    }

    // Alter grob gestuft, damit sich der Text nicht jede Sekunde ändert.
    // lastMs vor dem Aufruf lesen (der Modbus-Worker schreibt parallel), 0 = noch nie.
    Cell ageCell(const char* key, uint32_t lastMs, const char* neverText, const char* freshText)
    {
        if (lastMs == 0) return {key, neverText, "gray"};
        const uint32_t age = millis() - lastMs;
        if (age < 30000) return {key, freshText, "green"};
        if (age < 60000) return {key, "vor < 1 min", "yellow"};
        const uint32_t minutes = age / 60000;
        if (minutes < 120) return {key, "vor " + std::to_string(minutes) + " min", "red"};
        return {key, "vor " + std::to_string(minutes / 60) + " h", "red"};
    }

    const char* meterTypeText(BaseMeterChannel& meter)
    {
        if (meter.isProducer()) return "Erzeuger · Wechselrichter (SolarEdge)";
        // Verbraucher: KElectric antwortet auf FC3, SDM630 auf FC4.
        if (meter.functionCode() == EEX_FC_READ_INPUT)
            return meter.isSmartMeter() ? "Verbraucher · SDM630 · Smart Meter" : "Verbraucher · SDM630";
        return meter.isSmartMeter() ? "Verbraucher · KElectric · Smart Meter" : "Verbraucher · KElectric";
    }

    // Alle Zeilen mit veränderlichen Zellen, in fester Reihenfolge:
    // EX.1 (EX1_ROWS), Modbus-Server, je Port, je Zähler, je Virtuellem Schalter.
    std::vector<Row> buildRows(EnergyEdgeModule& module)
    {
        std::vector<Row> rows;
        EnergyEdgeStatus s;
        module.webStatus(s);

        if (!s.apiPolled)
            rows.push_back({"api", {{"v", "wird nicht abgefragt", "gray"}}});
        else if (s.apiReachable)
            rows.push_back({"api", {{"v", "erreichbar", "green"}}});
        else
            rows.push_back({"api", {{"v", "nicht erreichbar", "red"}}});

        // Werte nur zeigen, solange die API antwortet - sonst wären sie veraltet.
        const bool valid = s.apiPolled && s.apiReachable && s.pointUpdatedMs != 0;
        std::string battery = "-", grid = "-";
        if (valid)
        {
            // Die API liefert Laden und Entladen getrennt und kein Netz: Netz folgt aus der
            // Energiebilanz (wie beim KO "Netzleistung").
            const long batteryW = lroundf(s.batDischargeW - s.batChargeW);
            const long gridW = lroundf(s.consW - s.pvW + s.batChargeW - s.batDischargeW);
            if (batteryW > 0)
                battery = "Entladen " + std::to_string(batteryW) + " W";
            else if (batteryW < 0)
                battery = "Laden " + std::to_string(-batteryW) + " W";
            else
                battery = "0 W";
            if (gridW > 0)
                grid = "Bezug " + std::to_string(gridW) + " W";
            else if (gridW < 0)
                grid = "Einspeisung " + std::to_string(-gridW) + " W";
            else
                grid = "0 W";
        }
        rows.push_back({"pv", {{"v", valid ? wattText(s.pvW) : "-", nullptr}}});
        rows.push_back({"cons", {{"v", valid ? wattText(s.consW) : "-", nullptr}}});
        rows.push_back({"bat", {{"v", battery, nullptr}}});
        rows.push_back({"soc", {{"v", valid ? std::to_string(lroundf(s.soc)) + " %" : "-", nullptr}}});
        rows.push_back({"grid", {{"v", grid, nullptr}}});
        rows.push_back({"age", {ageCell("v", s.pointUpdatedMs, "noch keine Antwort", "aktuell")}});

        rows.push_back({"srv", {{"v", s.serverStarted ? "gestartet" : "nicht gestartet", s.serverStarted ? "green" : "red"}}});

        for (uint8_t i = 0; i < module.portCount(); i++)
        {
            const EnergyEdgePortStatus p = module.portStatus(i);
            rows.push_back({"p" + std::to_string(p.port),
                            {{"cl", std::to_string(p.clients), nullptr}, {"rs", std::to_string(p.restarts), nullptr}}});
        }

        size_t n = 0;
        for (BaseMeterChannel* meter : module.meters())
        {
            const uint32_t lastRequestMs = meter->lastRequestMs(); // vor millis() lesen (Worker läuft parallel)
            const bool smart = meter->isSmartMeter();
            rows.push_back({"m" + std::to_string(++n),
                            {{"w", wattText(meter->currentWatt()), nullptr},
                             {"imp", smart ? kwhText(meter->importKwh()) : "-", nullptr},
                             {"exp", smart ? kwhText(meter->exportKwh()) : "-", nullptr},
                             ageCell("q", lastRequestMs, "noch keine Abfrage", "aktiv")}});
        }

        n = 0;
        for (VirtualSwitchChannel* sw : module.switches())
        {
            const bool on = sw->hasState() && sw->state();
            rows.push_back({"s" + std::to_string(++n),
                            {{"st", !sw->hasState() ? "-" : (on ? "Ein" : "Aus"), on ? "green" : "gray"}}});
        }
        return rows;
    }

    std::string rowJson(const Row& row)
    {
        std::string json = "{\"id\":\"" + jsonEscape(row.id) + "\",\"f\":{";
        std::string classes;
        for (size_t i = 0; i < row.cells.size(); i++)
        {
            const Cell& cell = row.cells[i];
            if (i > 0) json += ",";
            json += "\"" + std::string(cell.key) + "\":\"" + jsonEscape(cell.text) + "\"";
            if (cell.cls != nullptr)
            {
                if (!classes.empty()) classes += ",";
                classes += "\"" + std::string(cell.key) + "\":\"" + cell.cls + "\"";
            }
        }
        json += "}";
        if (!classes.empty()) json += ",\"c\":{" + classes + "}";
        json += "}";
        return json;
    }

    std::string cellsHtml(const Row& row)
    {
        std::string html;
        for (const Cell& cell : row.cells)
        {
            html += "<td data-f='" + std::string(cell.key) + "'";
            if (cell.cls != nullptr) html += " class='" + std::string(cell.cls) + "'";
            html += ">" + htmlEscape(cell.text) + "</td>";
        }
        return html;
    }

    // Zeile einer attribute-table: Bezeichnung + Zellen der Zeile.
    std::string attributeRowHtml(const char* label, const Row& row)
    {
        return "<tr id='" + row.id + "'><td>" + label + "</td>" + cellsHtml(row) + "</tr>";
    }
} // namespace

void EnergyEdgeWebPage::setup()
{
    openknxNetwork.webserver.addMenuItem("EnergyEdge", "/eex", 64);
    openknxNetwork.webserver.addRoute(WEB_GET, "/eex", [this](WebRequest& req, WebResponse& res) { handleStatus(req, res); });
    // Neu verbundene Seite: alle Zeilen einmal senden. Hier nur merken, gesendet wird im loop().
    openknxNetwork.webserver.ui.receiveMessage([this](const char* key, const char* data, size_t len) {
        (void)data;
        (void)len;
        if (strcmp(key, "connect") == 0) _sendAll = true;
    });
}

void EnergyEdgeWebPage::loop()
{
    auto& webserver = openknxNetwork.webserver;
    if (!webserver.ui.hasClients()) return;
    if (millis() - _lastSentMs < 1000) return;
    _lastSentMs = millis();

    const std::vector<Row> rows = buildRows(_module);
    bool all = _sendAll;
    _sendAll = false;
    if (_sentHash.size() != rows.size())
    {
        _sentHash.assign(rows.size(), 0);
        all = true;
    }
    for (size_t i = 0; i < rows.size(); i++)
    {
        const std::string json = rowJson(rows[i]);
        const size_t hash = std::hash<std::string>()(json);
        if (!all && hash == _sentHash[i]) continue;
        // Sendepuffer voll: beim nächsten Durchlauf weitermachen
        if (!webserver.txFits("eex", json.size()))
        {
            if (all) _sendAll = true;
            return;
        }
        webserver.ui.sendMessage("eex", json.c_str(), json.size());
        _sentHash[i] = hash;
    }
}

void EnergyEdgeWebPage::handleStatus(WebRequest& req, WebResponse& res)
{
    (void)req;
    const std::vector<Row> rows = buildRows(_module);
    size_t r = 0;
    std::string html = "<div class='container'><h1>EnergyEdge</h1>";

    html += "<h2>EX.1</h2><table class='attribute-table'><tbody>";
    for (size_t i = 0; i < EX1_ROWS; i++)
        html += attributeRowHtml(EX1_LABELS[i], rows[r++]);
    html += "</tbody></table>";
    html += "<p class='gray'>Werte aus der lokalen API des EX.1 (/v2/point). Das Netz wird aus Verbrauch, PV und Batterie berechnet.</p>";

    html += "<h2>Modbus-Server</h2><table class='attribute-table'><tbody>";
    html += attributeRowHtml("Server", rows[r++]);
    html += "</tbody></table>";
    if (_module.portCount() > 0)
    {
        html += "<table><thead><tr><th>Port</th><th>Aktive Verbindungen</th><th>Neustarts in Folge</th></tr></thead><tbody>";
        for (uint8_t i = 0; i < _module.portCount(); i++)
        {
            const Row& row = rows[r++];
            html += "<tr id='" + row.id + "'><td>" + row.id.substr(1) + "</td>" + cellsHtml(row) + "</tr>";
        }
        html += "</tbody></table>";
    }

    html += "<h2>Zähler</h2>";
    if (_module.meters().empty())
        html += "<p class='yellow'>Kein Zähler konfiguriert. Zähler werden in der ETS als Kanal mit der Kategorie Energiemessung, Smart Meter oder Wechselrichter angelegt.</p>";
    else
    {
        html += "<table><thead><tr><th>Name</th><th>Unit-ID</th><th>Port</th><th>Typ</th><th>Leistung</th><th>Bezug</th>"
                "<th>Einspeisung</th><th>Abfrage durch EX.1</th></tr></thead><tbody>";
        for (BaseMeterChannel* meter : _module.meters())
        {
            const Row& row = rows[r++];
            html += "<tr id='" + row.id + "'><td>" + htmlEscape(channelName(meter->index())) + "</td><td>" + std::to_string(meter->unitId()) + "</td><td>" + std::to_string(meter->port()) + "</td>";
            html += "<td>" + std::string(meterTypeText(*meter)) + "</td>" + cellsHtml(row) + "</tr>";
        }
        html += "</tbody></table>";
    }

    if (!_module.switches().empty())
    {
        html += "<h2>Virtuelle Schalter</h2>";
        html += "<table><thead><tr><th>Name</th><th>Geräte-ID im EX.1</th><th>Zustand</th></tr></thead><tbody>";
        for (VirtualSwitchChannel* sw : _module.switches())
        {
            const Row& row = rows[r++];
            html += "<tr id='" + row.id + "'><td>" + htmlEscape(channelName(sw->index())) + "</td><td>" + (sw->hasDeviceId() ? htmlEscape(sw->deviceId()) : std::string("(ohne ID: einziger Schalter)")) + "</td>";
            html += cellsHtml(row) + "</tr>";
        }
        html += "</tbody></table>";
    }

    // base.js wird mit defer geladen: OpenKNX gibt es erst ab DOMContentLoaded.
    html += "<script>document.addEventListener('DOMContentLoaded',function(){OpenKNX.on('eex',function(d){"
            "var j=JSON.parse(d);"
            "var r=document.getElementById(j.id);if(!r)return;"
            "for(var k in j.f){var c=r.querySelector('[data-f=\"'+k+'\"]');if(c){c.textContent=j.f[k];if(j.c&&j.c[k])c.className=j.c[k];}}"
            "});});</script>";
    html += "</div>";

    res.setContentType("text/html; charset=UTF-8");
    res.setLayout(true);
    res.setActiveMenu("/eex");
    res.send(html.c_str());
}

#endif
