# Album Client

Cloud photo album services over the IoT Client's public ATOP generic call:
the Tuya `tc` file-push channel. The CMake target is `tuya_album_client`;
the public header is `album_client.h`. This layer is protocol only — no MQTT
loop, no storage backend, no timers, no retries, no UI. The POSIX example
(`examples/posix/album/`, later phases) owns scheduling, the fileStorageDl
event machine, disk layout, and display.

## Language

- **tc channel**: the cloud's file-push subsystem reached through
  `thing.tc.*` ATOP interfaces.
- **tckey**: per-device AES-128 key, base64 on the wire, decoded to exactly
  16 bytes. Idempotent server-side: repeated `tc.init` returns the same key.
  Decrypts every pushed fragment; see the fragmentation note below.
- **skill**: the capability declaration nested as a JSON *string* in the
  `tc.init` body (`sdkVer`/`resolution`/`maxFs`/`maxFc`/`checksumAlg`/
  `allowFormats`). `allowFormats` is an array inside that string.
- **storage credentials**: fragment-scoped `{provider, ak, sk, bucket,
  endpoint, token, region, path}` from `config.get`. Refetch per file; never
  cache across files.
- **folder manifest page**: one `thing.tc.album.folder.item.get` response —
  names only (`realFn`, `objectKey` basename fallback). Photos themselves are
  already local via the push channel; the manifest never downloads anything.
- **Named wrapper** and **Generic call** retain the IoT Client's meanings.

## Contracts

- Public APIs are synchronous. The app owns scheduling and serializes use
  with client teardown. No request is retried here: a rebinding-induced
  `SING_VALIDATE_FALED` rejection is the caller's signal to retry (the tc
  service's key propagation lags a rebind).
- Memory comes from the borrowed IoT PAL. cJSON uses the SDK-wide allocator
  installed by `iot_init`; never install a second set of hooks here.
- Output structs must be zeroed on entry for the parsers; failures leave no
  partially parsed output (`album_folder_page_free` runs on every error
  path). Free pages with the same live client.
- Preserve `OPRT_ATOP_BUSINESS_ERROR` with the cloud rejection code/message.
  An accepted envelope is not enough: each result must match its operation's
  shape. Absent/null/false results are invalid. Strings are never silently
  truncated — an overlong field fails the whole call with
  `OPRT_INVALID_RESULT`; a folder name longer than `ALBUM_ITEM_NAME_MAX` is
  dropped from the page instead (a name the album cannot store on disk is
  unusable either way).
- Empty credential fields are tolerated (some providers leave `sk` empty)
  except `provider`, which decides the URL/auth shape.

## Wire facts (real-device verified in the tuya-agentic-ac79 port)

- Interface versions: `thing.tc.init` and `thing.tc.config.get` are `"2.0"`.
  `thing.tc.album.folder.item.get` is `"1.0"` — assumed from the reference
  product firmware, pending real-device alignment; fix
  `ALBUM_ATOP_VER_FOLDER` if the cloud rejects it.
- **The body `t` and the URL `t` must carry the same second.** The tc
  service re-signs with both; a one-second difference returns
  `SING_VALIDATE_FALED`. `album_call` stamps the body `t` from PAL UTC
  immediately before `iot_atop_call` re-reads the clock for the URL — same
  PAL, microseconds apart; a second-boundary straddle surfaces as that same
  cloud rejection and is retryable by the caller.
- `nextCursorId` arrives as a number or a numeric string; 0/absent/empty
  means the last page.
- **Fragment download** (`album_storage_dl.c`): provider coverage is COS, S3
  and Azure — the three verified against the real cloud. OSS/GCS URL shapes
  are documented upstream but their signing is unverified, so they fail
  closed with `OPRT_NOT_SUPPORTED` until someone can align them on-device.
  COS signs q-sign (HMAC-SHA1, 5-minute validity), S3 signs AWS4 with
  UNSIGNED-PAYLOAD plus the session token, Azure rides the SAS token in the
  URI and sends `x-ms-blob-type`/`x-ms-version` (parsed from the token's
  `sv=` parameter). The signing functions are pinned by known-answer tests
  computed independently with Python's hmac/hashlib.
- Transport profile (ac79 parity): TLS 1.2, Tuya ciphersuite list, **no peer
  verification** — fragments carry their own tckey confidentiality, so a
  MITM cannot forge a photo, only replay or deny. Server-auth hardening
  (CA bundle for the storage endpoints) is a pending cross-cutting change.
- `album_storage_download_fragment` works in a caller-owned buffer and
  returns a pointer *into* it (plaintext at offset 64); the read loop runs
  to peer close (`Connection: close`), with Content-Length cross-checked in
  the parse step. No application-layer retry: any fragment failure fails the
  whole file, per the product contract.
- **Event machine** (`album_dl.c`): three app-wired roles, no module threads
  — `album_dl_mqtt_message` (MQTT thread: filter protocol-64 frames, enqueue
  raw text), `album_dl_process` (worker: one event per call; `uploaded` may
  block on downloads for seconds), `album_dl_poll_publish` (main loop: pump
  replies through `iot_client_publish`). Never publish from the MQTT
  callback — coreMQTT is not reentrant. Rings trade one slot for empty/full
  (depth N holds N-1); a failed publish keeps its reply at the queue head
  and is retried on the next pump, a dropped event is gone (both ac79
  lessons). `album_dl_start` performs exactly one tc.init — retry policy
  (rebind-induced key lag surfaces as a rejection) belongs to the caller.
- Reply envelope: `{"protocol":65,"t":<PAL s>,"data":{reqType:"fileStorageDl",
  sid (string-mirrored), event, code, prefix?, realFn?, meta?}}`. Every
  reply carries reqType/sid/prefix — the per-file query/delete replies
  include them too (the product doc abbreviates those examples; assuming
  the full envelope is harmless and matches the other replies). The
  device-initiated delete report carries prefix/meta from the persisted
  record and no sid.
- uploaded handling: per-fragment config.get (fragment-scoped credentials),
  single fragment zero-copy from the working buffer, multi-fragment
  assembled up to maxFs; JPEG SOI / mp4 ftyp magic check before store_save;
  video rejected when the skill did not declare mp4; realFn and fragment
  names are leaf-only (no '/', no '..'), realFn capped at the album name
  limit; title is the one field truncated (not rejected) per the documented
  cloud contract. Unknown events are consumed silently (forward
  compatibility), unhandled-but-known ones log a warning.
- Push-side facts for the later event machine (not this layer): fileStorageDl
  downlink is MQTT `protocol: 64` with `data.reqType == "fileStorageDl"`;
  device replies go up as `protocol: 65` on the photo-frame product family
  (19 is the printer family — the tc service dispatches by protocol number);
  fragments decrypt as `[64B header: ver[4]+iv[16]+reserved[44]][AES-128-CBC
  body]` keyed by tckey, PKCS7-stripped on the final fragment.
