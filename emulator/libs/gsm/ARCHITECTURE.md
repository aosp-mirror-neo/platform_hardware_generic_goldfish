# Component: GSM & SMS Encoding (`gsm`)

**Role:** Unicode-to-GSM-7 default alphabet conversion, UCS-2 validation, SMS address parsing, and SMS-SUBMIT / SMS-DELIVER PDU encoding utilities.
**Location:** `hardware/generic/goldfish/emulator/libs/gsm`
**Namespace:** `goldfish::gsm`

## Integration Guide

| Class / Interface | Bazel Target | Header Path | Description |
| :--- | :--- | :--- | :--- |
| `UnicodeToGsm7`, `IsValidUcs2`, `CalculateGsm7SizeSeptets`, `CalculateUcs2SizeSymbols` | `:alphabet` | `include/goldfish/gsm/alphabet.h` | Unicode → GSM 7-bit character mapping and message segment size calculators. |
| `SmsAddress`, `SmsPdu`, `ParseSmsAddress`, `SmsPdusFromUtf8`, `SmsDeliverPdusFromUtf8`, `SmsPdusFromBinary`, `CalculateGsm7NumPdus` | `:sms` | `include/goldfish/gsm/sms.h` | Phone-number address parsing, raw binary PDU wrapping, and multi-part GSM7 / UCS2 SMS-SUBMIT / SMS-DELIVER PDU encoding. |

## Dependencies

*   **Core:** `//emulator/libs/parsing:utf8_iterator`, `@abseil-cpp//absl/status:statusor`, `@abseil-cpp//absl/strings`, `@abseil-cpp//absl/time`, `@utf8proc`.

## Threading Model

*   **Stateless & Thread Safe:** All conversion and PDU builders are pure functions with no mutable shared state.
