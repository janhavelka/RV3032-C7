# Security Policy

## Supported Versions

| Version | Supported          |
| ------- | ------------------ |
| 3.x     | :white_check_mark: |
| < 3.0   | :x:                |

## Reporting a Vulnerability

If you discover a security vulnerability within this library, please follow responsible disclosure:

1. **Do NOT** open a public GitHub issue.
2. Email the maintainer at: `info@thymos.cz`.
3. Include:
   - A description of the vulnerability
   - Steps to reproduce
   - Potential impact
   - Any suggested fixes (optional)

We will acknowledge receipt within 48 hours and aim to provide a fix or mitigation within 14 days for critical issues.

## Scope

This library talks to one I2C device through application-supplied callbacks.
It performs no dynamic allocation in steady state, contains no network code,
and writes nothing outside the RV-3032-C7 itself. `Config::enableEepromWrites`
defaults to false and gates generic C0–C5 configuration persistence and typed
CB–EA user EEPROM writes.

Calling `ensurePrimaryCellConfiguration()` explicitly authorizes provisioning
even with that flag false. It reads persistent C0 directly and makes no EEPROM
write when correct. A proven mismatch permits at most one C0 `WRITE_ONE` per
invocation. Repairing the active mirror can still require I2C writes. Neither
the driver lifecycle nor recovery starts provisioning. EEPROM wear limits
apply to both paths. See the endurance note in `docs/DEVICE_REFERENCE.md`.
