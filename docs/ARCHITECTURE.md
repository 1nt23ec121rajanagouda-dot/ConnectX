# ConnectX System Architecture

## 1. Component Architecture

```mermaid
flowchart LR
    CLI["connectx_cli (Terminal UI)"] --> Core["connectx_client_core (TLS + Strand + Reconnect + Dedup)"]
    GUI["connectx_gui (Qt 6 Widgets + Queued Signals)"] --> Core
    Bench["connectx_bench (Load Generator)"] --> Core

    Core -->|"TLS 1.3 / 4B Len + UTF-8 JSON"| Acceptor["Server Acceptor + Asio io_context Pool"]
    Acceptor --> Session["Session (Per-Socket Strand + FrameDecoder + Bounded Write/Replay Queues)"]
    Session --> Router["Server Router + TokenBucketRateLimiter"]
    Router --> AuthPool["AuthPool (BoundedQueue + Argon2id Workers)"]
    Router --> Registry["OnlineRegistry (user_id -> session_id + weak_ptr)"]
    Router --> DbExec["DbExecutor (Single Dedicated Writer Thread)"]
    DbExec --> Store["Store (SQLite WAL + Prepared Statements + Transactions)"]
```

---

## 2. Database Entity Relationship Diagram

```mermaid
erDiagram
    users ||--o{ group_membership_periods : has
    users ||--o{ group_invitations : receives
    users ||--o{ messages : sends
    users ||--o{ message_recipients : receives
    groups ||--o{ group_membership_periods : tracks
    groups ||--o{ group_invitations : issues
    groups ||--o{ messages : contains
    messages ||--o{ message_recipients : targets

    users {
        INTEGER id PK
        TEXT username
        TEXT username_canonical UK
        TEXT password_hash
        INTEGER created_at_ms
    }

    groups {
        INTEGER id PK
        TEXT name
        TEXT name_canonical
        INTEGER owner_user_id FK
        INTEGER created_at_ms
        INTEGER deleted_at_ms
    }

    group_membership_periods {
        INTEGER id PK
        INTEGER group_id FK
        INTEGER user_id FK
        TEXT role
        INTEGER start_after_message_id
        INTEGER end_at_message_id
        INTEGER joined_at_ms
        INTEGER left_at_ms
    }

    group_invitations {
        INTEGER id PK
        INTEGER group_id FK
        INTEGER invited_user_id FK
        INTEGER invited_by_user_id FK
        TEXT status
        INTEGER created_at_ms
        INTEGER updated_at_ms
    }

    messages {
        INTEGER id PK
        INTEGER sender_id FK
        TEXT client_message_id
        TEXT conv_type
        INTEGER peer_user_id FK
        INTEGER group_id FK
        TEXT body
        TEXT body_sha256
        INTEGER created_at_ms
    }

    message_recipients {
        INTEGER message_id PK
        INTEGER recipient_id PK
        INTEGER status
        INTEGER stored_at_ms
        INTEGER delivered_at_ms
        INTEGER read_at_ms
        INTEGER cancelled
    }
```

---

## 3. End-to-End Message Flow Sequence

```mermaid
sequenceDiagram
    participant Raj as "Raj (ClientCore)"
    participant RajSess as "Raj Session Strand"
    participant DB as "DbExecutor Thread (SQLite WAL)"
    participant Reg as "OnlineRegistry"
    participant RahulSess as "Rahul Session Strand"
    participant Rahul as "Rahul (ClientCore)"

    Raj->>RajSess: TLS Frame SEND_PRIVATE (client_message_id=m101)
    Note over RajSess: Session::do_read -> FrameDecoder::feed -> Server::handle_send_private
    RajSess->>DB: DbExecutor::submit(store_private_message)
    DB->>DB: BEGIN IMMEDIATE -> idempotency check -> INSERT messages + message_recipients -> COMMIT
    DB-->>RajSess: post(strand_) StoredMessageResult (id=501)
    RajSess-->>Raj: ACK (message_id=501, status=STORED)
    RajSess->>Reg: find_session(rahul_id) [short mutex lock, copy shared_ptr]
    alt Rahul is online
        RajSess->>RahulSess: send_json(PRIVATE_MESSAGE)
        RahulSess-->>Rahul: TLS Frame PRIVATE_MESSAGE (id=501)
        Rahul->>Rahul: Dedup seen_message_ids_.insert(501)
        Rahul-->>RahulSess: ACK_DELIVERED ([501])
        RahulSess->>DB: mark_delivered(rahul_id, [501]) -> status=1
        DB-->>RajSess: RECEIPT_UPDATE(DELIVERED)
    else Rahul is offline
        Note over DB: Remains status=0 in message_recipients; replayed via AUTH_OK on next LOGIN
    end
```

---

## 4. Code Path Trace (File & Function Level)

1. **Client Send:** `ClientCore::send_private()` (`client/src/client_core.cpp`) generates `client_message_id`, wraps JSON in `send_request()`, posts to `strand_`, encodes via `cx::protocol::encode_frame()` (`common/src/protocol.cpp`), and transmits via `boost::asio::async_write()` inside `ClientCore::do_write()`.
2. **Server Receive & Decode:** `Session::do_read()` (`server/src/session.cpp`) reads TLS bytes into `read_buf_`, feeds `FrameDecoder::feed()` (`common/src/protocol.cpp`), and dispatches each parsed JSON object to `Server::handle_frame()` (`server/src/server.cpp`).
3. **Auth & Validation:** `Server::handle_send_private()` checks `session->is_authenticated()`, normalizes recipient username (`cx::security::normalize_username`), validates text size/UTF-8 (`cx::security::validate_chat_text`), checks token bucket (`msg_limiter_.allow(...)`), and hashes payload (`cx::security::sha256_hex`). Sender identity comes strictly from `session->user_id()`.
4. **Atomic Persistence:** `db_exec_.submit()` (`database/src/db_executor.cpp`) queues the task onto `BoundedQueue` processed serially by the dedicated SQLite thread. `Store::store_private_message()` (`database/src/store.cpp`) opens a `Transaction::begin_immediate()`, verifies `(sender_id, client_message_id)` idempotency, inserts into `messages` and `message_recipients(status=0)`, and commits before posting the result back to `session->strand_executor()`.
5. **Delivery & Backpressure:** Back on `Raj`'s `strand_`, `Server` replies `ACK(STORED)` and looks up `Rahul` in `OnlineRegistry::find_session()` (`server/src/online_registry.cpp`) without holding any lock across network calls. `Rahul`'s `Session::send_json()` pushes onto `write_queue_` (disconnecting with `SLOW_CONSUMER` if backlogged beyond limits).
6. **Client Receive & UI:** `ClientCore::do_read()` -> `ClientCore::dispatch_incoming()` deduplicates `message_id`, sends `ACK_DELIVERED`, and invokes `cbs.on_chat_message`. In Qt (`gui/src/chat_window.cpp`), callbacks emit Qt signals connected with `Qt::QueuedConnection` so `ChatWindow::handleChatMessage()` updates the UI safely on the Qt main thread using `Qt::PlainText` labels.

---

## 5. Thread Ownership, Lifetimes, and Tradeoffs

- **Asio I/O Pool (`config_.io_threads`):** Runs `io_context::run()`. Per-socket reads/writes/timers are serialized by `boost::asio::strand`, guaranteeing at most one outstanding `async_write` per socket without explicit mutex locks on session state.
- **Why `std::shared_ptr` is used (and nowhere unnecessary):**
  - `Session` and `ClientCore` use `std::enable_shared_from_this` so async Boost.Asio lambdas capture `self = shared_from_this()`, keeping socket, SSL stream, strand, and write buffers alive across asynchronous kernel I/O completions.
  - `OnlineRegistry` stores `std::weak_ptr<Session>` so the registry never artificially extends a closed session's lifetime, while `find_session()` promotes it to a temporary `std::shared_ptr` safely outside the mutex.
  - `ServerMetrics` uses `std::shared_ptr` across `Server`, `Session`, `AuthPool`, and `DbExecutor` because counters use lock-free `std::atomic` updates across thread pools.
- **AuthPool (`config_.auth_workers`):** Offloads CPU/memory-heavy Argon2id operations (~20-60 ms) off I/O threads via a bounded queue (`BoundedQueue`) so login storms cannot stall active chat routing or heartbeats.
- **DbExecutor (1 writer thread + SQLite WAL):** Eliminates `SQLITE_BUSY` write-lock contention across threads, avoids holding locks on I/O threads, and serializes `MAX(id)` reads used for exact group membership-period boundaries (`start_after_message_id`, `end_at_message_id`).
- **Stale Disconnect Protection:** Every authenticated connection gets a monotonic `session_id`. `OnlineRegistry::unregister_if_match(user_id, session_id)` removes the user only if `entry.session_id == session_id`, preventing a slow disconnect on an old socket from erasing a newly logged-in session.
