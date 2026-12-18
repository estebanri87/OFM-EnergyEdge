### Modbus-Server-Ports

- **Modbus-Port Verbraucher** (Standard 502): Port, auf dem KElectric-/SDM630-Kanäle vom
  EX 1 gelesen werden. Mehrere Verbraucher werden über die Modbus-Unit-ID getrennt.
- **Modbus-Port Erzeuger** (Standard 1502): Port für Wechselrichter-Kanäle (SolarEdge).
  Getrennt vom Verbraucher-Port, da der EX 1 den Wechselrichter über IP/Port adressiert.
- **Gerät neu starten, wenn der Modbus-Server ausgefallen bleibt** (Standard aus): Liest der
  EX 1 auf einem Port 3 Minuten lang nicht mehr, obwohl er es seit dem Start schon getan
  hat, startet das Modul den Modbus-Server dieses Ports selbständig neu. Mit dieser Option
  wird nach drei erfolglosen Versuchen (rund 12 Minuten) zusätzlich das ganze Gerät neu
  gestartet - höchstens einmal je Ausfall.

