# Phantom Core – Cloud Backend API Specification

## Overview

The Phantom Core cloud backend is a stateless REST service that receives
signed beacon payloads from Phantom Core devices (via LoRa gateways or
BLE relay apps), stores encrypted location history, accepts forensic sensor
logs, and exposes tamper event records to authenticated owners.

All payloads are signed with the device's ATECC608B P-256 private key and
verified server-side using the registered device public key.  Location data
is encrypted with the owner's public key so that **only the owner can
decrypt it**.

---

## Base URL

```
https://api.phantomcore.io/v1
```

---

## Authentication

| Endpoint            | Auth required | Method                                   |
|---------------------|---------------|------------------------------------------|
| POST /beacon        | None (signed payload provides authenticity) | ECDSA-P256 payload signature |
| GET  /location/{id} | Owner auth    | HTTP header: `X-Owner-Sig: <base64>`     |
| POST /forensic_log  | Device auth   | ECDSA-P256 header signature              |
| GET  /tamper_events/{id} | Owner auth | HTTP header: `X-Owner-Sig: <base64>` |

Owner authentication:
```
X-Owner-Sig: base64( ECDSA_P256_sign( owner_privkey, SHA256(request_path + timestamp) ) )
X-Timestamp: <unix_seconds>
```

---

## Endpoints

### POST /beacon

Ingest a signed beacon payload from a Phantom Core device (relayed by
LoRa gateway or BLE companion app).

**Request body** (application/octet-stream, 93 bytes):

```
Bytes  0-8   : device_serial (9 bytes)
Bytes  9-28  : phantom_beacon_t (20 bytes)
               [0-3]  latitude  (int32, ×1e-6 deg)
               [4-7]  longitude (int32, ×1e-6 deg)
               [8-11] timestamp (uint32 unix)
               [12]   battery_pct (uint8)
               [13]   flags (uint8)
               [14-19] sig_trunc (6 bytes)
Bytes 29-92  : full ECDSA-P256 signature r||s (64 bytes)
```

**Verification** (server-side):
1. Look up device public key by `device_serial`.
2. Verify `ECDSA_P256_verify(device_pubkey, SHA256(bytes[9..28]), sig)`.
3. If valid: store beacon with server timestamp.

**Response 200 OK**:
```json
{
  "status": "ok",
  "server_ts": 1700000000,
  "device_id": "0123456789ABCDEF01"
}
```

**Response 400 Bad Request** (signature invalid or unknown device):
```json
{ "error": "invalid_signature" }
```

---

### GET /location/{device_id}

Retrieve the encrypted location history for a device.  Only the owner
(holder of the corresponding private key) can decrypt the response.

**Path parameter**: `device_id` – hex string of 9-byte device serial.

**Query parameters**:
- `since` (optional): Unix timestamp; return only records after this time.
- `limit` (optional): Maximum number of records (default 100, max 1000).

**Response 200 OK** (application/json):
```json
{
  "device_id": "0123456789ABCDEF01",
  "count": 42,
  "encrypted_records": [
    {
      "server_ts": 1700001000,
      "ciphertext": "<base64-encoded ECIES ciphertext>",
      "nonce":      "<base64 12-byte nonce>"
    }
  ]
}
```

Encryption scheme:
- ECIES with owner P-256 public key
- AES-256-GCM symmetric cipher
- Ephemeral ECDH key per record
- Each `ciphertext` decrypts to the raw `phantom_beacon_t` (20 bytes)

**Response 401 Unauthorized**: Invalid or missing `X-Owner-Sig`.

---

### POST /forensic_log

Submit a complete sensor log blob for forensic archival with an RFC 3161
timestamp receipt.

**Request** (multipart/form-data):
- Part `header`: `cloud_forensic_header_t` binary (see layer7_cloud.h)
- Part `blob`:   Raw sensor_record_t array (may be gzip-compressed)

**Server processing**:
1. Verify header signature against registered device public key.
2. Verify SHA-256(blob) matches `log_digest` in header.
3. Request RFC 3161 timestamp from a trusted TSA (e.g. Sectigo Freemium TSA).
4. Store blob + timestamp receipt.

**Response 200 OK**:
```json
{
  "status": "stored",
  "record_count": 25920,
  "rfc3161_ts_receipt": "<base64-encoded DER TSTInfo>",
  "tsa": "tsa.sectigo.com"
}
```

---

### GET /tamper_events/{device_id}

Retrieve all logged tamper events for a device.

**Response 200 OK**:
```json
{
  "device_id": "0123456789ABCDEF01",
  "events": [
    {
      "server_ts":      1700005000,
      "device_ts":      1700004999,
      "latitude":       12.971599,
      "longitude":      77.594566,
      "battery_pct":    72,
      "trigger_source": "mesh_break"
    }
  ]
}
```

---

## Error Codes

| HTTP Status | `error` field          | Description                          |
|-------------|------------------------|--------------------------------------|
| 400         | `invalid_payload`      | Malformed binary payload             |
| 400         | `invalid_signature`    | ECDSA verification failed            |
| 401         | `owner_auth_required`  | Missing or invalid owner signature   |
| 404         | `device_not_found`     | Unknown device_id                    |
| 409         | `duplicate_beacon`     | Beacon timestamp already stored      |
| 429         | `rate_limit`           | Too many requests                    |
| 500         | `internal_error`       | Server error                         |

---

## Data Retention

| Data type        | Retention  | Notes                              |
|------------------|------------|------------------------------------|
| Location beacons | 90 days    | Owner can delete via DELETE /location/{id} |
| Forensic logs    | 7 years    | Legal hold; not deletable          |
| Tamper events    | Permanent  | Append-only ledger                 |

---

## Security Notes

1. **Device private key never leaves the ATECC608B** – the server only ever
   sees the public key (registered at manufacturing).
2. **Location records are encrypted with the owner's public key** – even if
   the server is compromised, location history cannot be read without the
   owner's private key.
3. **RFC 3161 timestamps** provide legally admissible proof-of-time for
   forensic logs (tamper-evident chain of custody).
4. **LoRa relay nodes** are untrusted – they relay binary payloads without
   being able to read or modify them (signatures detect any tampering).
