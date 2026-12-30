# HTTPS API

The web interface uses this API on port 443; so can you. The certificate is
self-signed, so `curl` needs `-k`.

- Log in with HTTP Basic, user `admin`. After 5 wrong passwords the gateway
  answers `429` for 30 seconds.
- Every `POST`, `PUT` and `DELETE` needs the header `X-ATS-Request: 1`, and with
  a body also `Content-Type: application/json`. This protects against requests
  from other websites.

```bash
curl -k -u admin https://<address>/api/status
curl -k -u admin -X POST https://<address>/api/reboot -H 'X-ATS-Request: 1'
```

| Method and path | What it does |
|---|---|
| `GET /api/setup` | Setup mode and whether a password is set. No login |
| `POST /api/password` | Set or change the password |
| `GET /api/status` | Bus, areas, alarm, display text, network |
| `GET /api/settings` | Settings. Passwords come back empty |
| `PUT /api/settings` | Change settings; send only the fields to change |
| `GET /api/panels`, `DELETE /api/panels/<id>` | Wireless panels |
| `GET /api/pairing`, `POST /api/pairing/open`, `/confirm`, `/cancel` | Pairing |
| `POST /api/firmware` | Upload a signed image as `application/octet-stream` |
| `GET /api/capture` | State of the bus capture |
| `POST /api/capture` | `{"action":"start"}`, `stop` or `clear` |
| `GET /api/capture/download` | Download the capture |
| `POST /api/reboot` | Restart |

An empty password in `PUT /api/settings` leaves the stored one as it is. The
gateway handles three connections at a time; the oldest gives way.
