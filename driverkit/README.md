# H200 DriverKit – Registrierung und Entwicklung

## App-IDs

Zwei explizite Bundle-IDs im Apple Developer Portal anlegen, sofern noch frei:

| Target | Bundle-ID |
|---|---|
| macOS-Host-App | `com.tarekwasfy.h200` |
| DriverKit-Dext | `com.tarekwasfy.h200.driver` |

Unter Certificates, Identifiers & Profiles → Identifiers → + → App IDs → Explicit App ID. Für die Host-App die Capability System Extension aktivieren. Für den Dext DriverKit (Development) und die SCSI-Controller-Familie für die Entwicklung wählen, soweit im Portal angeboten. PCI benötigt die passende Development-Konfiguration in den Entitlements. Die Namen können je nach Portalansicht variieren.

Apple DTS beschreibt für kostenpflichtige Entwicklerkonten öffentliche Development-Varianten ohne besondere Freigabe. Die PCI-Development-Konfiguration verwendet einen Wildcard-Match im Entitlement. Die tatsächliche Personality bleibt auf den Dell H200 beschränkt. Für eine Veröffentlichung mit PCI-Zugriff ist eine separate passende Freigabe nötig.

## Profile und Xcode

1. Den Test-Mac unter Devices registrieren, sofern er noch nicht registriert ist. Die Eignung des Hackintosh zur Registrierung und Aktivierung bleibt zu prüfen.
2. Unter Profiles → + → DriverKit Development die Dext-App-ID, ein Apple-Development-Zertifikat und den registrierten Mac auswählen. Profil generieren und herunterladen.
3. Für die Host-App ein Mac App Development-Profil mit System Extension erstellen oder Xcode Automatic Signing verwenden.
4. In Xcode für beide Targets dasselbe Team auswählen. Das Dext-Target verwendet `H200Driver.Development.entitlements`, die Host-App `Host.entitlements`. Die Vorlagen enthalten keine Signatur oder Apple-Freigabe.
5. Die Personality aus `Personality.template.plist` ist eine Vorlage für das Dext-Info.plist. Die Buildvariable wird durch Xcode aufgelöst. Die Klasse H200Driver muss implementiert werden.

## Hardware

PCI `1000:0072`, Subsystem `1028:1f1c`, SAS2008. Die PCI-Development-Berechtigung ist weit gefasst. Die Personality begrenzt das Matching auf diese IDs. Vor einer Aktivierung müssen alle am H200 angeschlossenen Volumes berücksichtigt werden. Ein IOC-Reset kann sie unterbrechen.

## Quellen

- Apple DTS zur Development-Konfiguration https://developer.apple.com/forums/thread/809202
- Apple DriverKit-Entitlements https://developer.apple.com/documentation/driverkit/requesting-entitlements-for-driverkit-development
- Apple Profile https://developer.apple.com/help/account/provisioning-profiles/create-a-driverkit-development-provisioning-profile
- Apple SCSIControllerDriverKit https://developer.apple.com/documentation/scsicontrollerdriverkit
