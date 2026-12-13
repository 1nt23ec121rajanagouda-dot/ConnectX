# ConnectX Three-Minute Live Demo Script

This script demonstrates real multi-process TLS chat across **Raj**, **Rahul**, and **Sneha**, including privacy isolation, unauthorized group rejection, server restart durability, unread count recovery, and read receipts.

## 0. One-Time Preparation (Before Demo)

```bash
./scripts/gen_certs.sh certs
cmake --preset default && cmake --build --preset default -j
```

Open **4 terminal windows** in the repository root.

---

## 1. Terminal 1 — Start the Server (`0:00 - 0:20`)

```bash
./build/default/connectx_server \
  --host 127.0.0.1 \
  --port 8443 \
  --db local_data/demo.db \
  --cert certs/server.crt \
  --key certs/server.key
```
Expected: `CONNECTX_SERVER_LISTENING 127.0.0.1:8443`

---

## 2. Terminals 2, 3, 4 — Launch & Register Raj, Rahul, Sneha (`0:20 - 1:00`)

Run in **Terminals 2, 3, and 4**:
```bash
./build/default/connectx_cli --host 127.0.0.1 --port 8443 --ca certs/ca.crt --hostname localhost
```
*(Or launch two Qt desktop instances via `./build/default/connectx_gui --host 127.0.0.1 --port 8443 --ca certs/ca.crt --hostname localhost` alongside a CLI window!)*

Register & sign in:
- **Terminal 2 (Raj):** `/register Raj` -> password -> `/login Raj`
- **Terminal 3 (Rahul):** `/register Rahul` -> password -> `/login Rahul`
- **Terminal 4 (Sneha):** `/register Sneha` -> password -> `/login Sneha`

Notice presence events (`[presence] Rahul is now online`) appear immediately without interrupting typing.

---

## 3. Private Chat Isolation & Group Permissions (`1:00 - 2:00`)

1. **Raj (T2):** `/msg Rahul Hey Rahul, private check!`
   - **Expected:** Rahul (T3) prints `[DM from Raj #1] Hey Rahul, private check!`; Raj gets `[ack] DM to Rahul #1 STORED`; **Sneha (T4) sees nothing**.
2. **Raj (T2):** `/group create team` -> `/group invite team Rahul`
3. **Rahul (T3):** `/group accept team`
4. **Sneha (T4) (Rejected Unauthorized Attempt):**
   - `/g team Let me in!` -> `[error:FORBIDDEN] You are not an active member of this group`
   - `/history group team` -> `[error:FORBIDDEN] Access to group history denied: not an active member`
5. **Raj (T2):** `/g team Welcome Rahul!` -> Delivered to Rahul only.
6. **Raj (T2) invites Sneha:** `/group invite team Sneha` -> **Sneha (T4):** `/group accept team` -> `/history group team` returns empty (pre-join history hidden).

---

## 4. Disconnect, Server Restart, Offline Replay & Read Receipts (`2:00 - 3:00`)

1. **Rahul (T3):** `/quit`
2. **Raj (T2):** `/msg Rahul Message while you were offline + server restart` -> `[ack] ... STORED`
3. **Terminal 1 (Server):** Press `Ctrl+C` (clean `SIGINT` shutdown), then restart with the exact same command:
   ```bash
   ./build/default/connectx_server --host 127.0.0.1 --port 8443 --db local_data/demo.db --cert certs/server.crt --key certs/server.key
   ```
   *(Raj auto-reconnects via exponential backoff + jitter and re-authenticates automatically!)*
4. **Terminal 3 (Rahul):** Re-launch `connectx_cli` and `/login Rahul`:
   - **Expected:** `AUTH_OK` shows `[unread] private Raj: 1 unread` and immediately prints `[REPLAY] [DM from Raj #...] Message while you were offline + server restart` **once**.
5. **Rahul (T3):** `/read private Raj` -> **Raj (T2)** receives `[receipt] msg #... -> READ by Rahul`.
6. **Bonus observability (`Raj T2`):** `/metrics` prints live server commit latency, replay counts, and connection metrics.

---

## Fallback Automated Terminal-Only Demo

Run the reproducible scripted multi-process demonstration:
```bash
./scripts/demo_smoke.sh build/default
```
