// WEATHER-NWS-TIMEOUT-01 RED arm fixture.
// Verbatim WeatherBackend.cpp:176-180 @7703a5e (shipped, pre-fix).
// Do not edit: run_gate.py hashes the embedded slice against the pin below.
#ifndef WEATHER_NWS_TIMEOUT_GATE_NWS_REQUEST_H
#define WEATHER_NWS_TIMEOUT_GATE_NWS_REQUEST_H

// ---- verbatim slice WeatherBackend.cpp:176-180 @7703a5e ----
// slice sha256 (no trailing newline) = 700c4a4a25c41c047de87108242c0087230f75ad738b9a60084b4723bda8b0a8
// Byte identity against the pinned git blob is checked by run_gate.py.
QNetworkRequest nwsRequest(const QUrl &url) {
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kNwsUserAgent));
    return req;
}
// ---- end verbatim slice ----

#endif  // WEATHER_NWS_TIMEOUT_GATE_NWS_REQUEST_H
