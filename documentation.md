# Smart Parking IoT System — Technical Documentation

**Generated:** 2 December 2026  
**Repository:** SmartParkingIOT  
**Scope:** Current working tree, including the uncommitted “Parking is full” message and the 20-second exit gate.

[TOC]

---

## 1. What the project is

A five-bay smart parking prototype that combines:

- an **ESP32** that measures each bay with ultrasonic sensors, drives a servo barrier gate, and shows status on a 16×2 I²C LCD;
- a **Spring Boot** application that stores reservations and bay state in PostgreSQL, serves the dashboard, and streams live updates over Server-Sent Events (SSE);
- a **web dashboard** where a driver can book a free bay and follow animated route arrows to the assigned bay;
- a **Python / OpenCV / EasyOCR** service that reads an arriving vehicle’s number plate, asks Spring which bay is assigned, and commands the ESP32 gate to open.

Typical chain:

```text
Book on website → drive to gate → Python reads plate → Spring returns assigned bay
→ ESP32 opens gate and shows "Go to spot N" → dashboard draws route
→ sensor detects the parked car → reservation completes and route clears
```

---

## 2. High-level architecture

```mermaid
flowchart LR
    subgraph Field["Physical site"]
        ESP["ESP32 firmware<br/>5 x HC-SR04<br/>servo gate<br/>16x2 I2C LCD"]
        CAM["USB webcam + Python ANPR"]
        DRV["Driver / vehicle"]
    end

    subgraph Server["Laptop"]
        SB["Spring Boot :8080"]
        DB[("PostgreSQL<br/>smart_parking")]
        WEB["Browser dashboard"]
    end

    DRV --> CAM
    CAM -- "POST /api/arrivals/match" --> SB
    CAM -- "GET /gate/open?spot=N" --> ESP
    ESP -- "POST /api/spot/update?spot=N" --> SB
    WEB -- "POST /register" --> SB
    SB -- "SSE /api/spots/events" --> WEB
    SB <--> DB
```

**Network model:** the ESP32 runs as a Wi-Fi **access point** (`SmartParking_ESP32`). The laptop running Spring Boot and Python joins that hotspot and is normally assigned `192.168.4.2`. The ESP32 is always `192.168.4.1`.

```text
ESP32 (AP) 192.168.4.1
   ├── Laptop 192.168.4.2  → Spring Boot :8080, Python ANPR, browser
   └── Servo, 5 ultrasonic sensors, I²C LCD
```

---

## 3. Repository map

| Path | Responsibility |
|---|---|
| `parking_arduino/smartparking_with_sping/smartparking_all_spots/smartparking_all_spots.ino` | **Active firmware**: 5 bays, gate, LCD, exit trigger, full detection |
| `parking_arduino/smartparking_with_sping/smartparking_with_sping.ino` | Older single-sensor sketch; reference only |
| `parking_spring/demo/` | Spring Boot backend + Thymeleaf dashboard |
| `parking_spring/demo/src/main/java/com/app/demo/controller/` | Web and REST controllers |
| `parking_spring/demo/src/main/java/com/app/demo/service/SpotEventService.java` | Effective bay status, SSE hub, arrival snapshots |
| `parking_spring/demo/src/main/java/com/app/demo/model/` | JPA entities `Reservation`, `SpotStatus` |
| `parking_spring/demo/src/main/java/com/app/demo/repository/` | Spring Data JPA repositories |
| `parking_spring/demo/src/main/java/com/app/demo/dto/` | API payload records |
| `parking_spring/demo/src/main/resources/templates/index.html` | Dashboard (HTML + CSS + JS in one file) |
| `parking_spring/demo/src/main/resources/application.properties` | PostgreSQL and JPA configuration |
| `smart parking_py/servo_code.py` | **Active ANPR + gate integration** |
| `smart parking_py/test_servo_code.py` | Mocked Python tests |
| `smart parking_py/number_match.py` | Legacy direct-DB ANPR (**marked DO NOT USE**) |
| `smart parking_py/webcam_anpr.py` | Legacy plate logger (**marked DO NOT USE**) |
| `README.md`, `parking_spring/README.md` | Partially outdated usage notes |

---

## 4. Backend — Spring Boot

### 4.1 Stack

- Java 17, Spring Boot **4.0.3**
- Spring MVC, Thymeleaf, Spring Data JPA
- PostgreSQL in production, H2 for tests
- Lombok

### 4.2 Entities

**`Reservation`** — table `reservations`

| Field | Meaning |
|---|---|
| `id` | Primary key |
| `plateNumber` | Normalized plate (letters/digits, uppercase) |
| `active` | `true` while the booking is still valid |
| `createdAt` | Row creation time |
| `matchedAt` | Gate recognition time; `null` while waiting |
| `spotNumber` | `SPOT-1` … `SPOT-5` |
| `reservedAt` | Booking time |

**`SpotStatus`** — physical state reported by the ESP32

| Field | Meaning |
|---|---|
| `spotNumber` | Primary key, `SPOT-1` … `SPOT-5` |
| `status` | `free` or `occupied` |
| `lastUpdated` | Last sensor update |
| `reservedPlate` | Legacy/unused; reservation display is computed |

There is **no foreign key** between the two tables; they are linked by the `spotNumber` string.

```mermaid
erDiagram
    RESERVATION {
        bigint id PK
        string plate_number
        boolean active
        timestamp created_at
        timestamp matched_at
        string spot_number
        timestamp reserved_at
    }
    SPOT_STATUS {
        string spot_number PK
        string status
        timestamp last_updated
        string reserved_plate
    }
    RESERVATION }o..o{ SPOT_STATUS : "same spotNumber (no FK)"
```

### 4.3 Reservation lifecycle

```mermaid
stateDiagram-v2
    [*] --> Waiting: POST /register
    Waiting --> EnRoute: plate matched at gate, active stays true
    EnRoute --> Completed: sensor reports occupied
    Waiting --> Waiting: repeat detection is idempotent
```

- **Waiting:** `active=true`, `matchedAt=null`. The bay shows `reserved`.
- **En route:** `active=true`, `matchedAt` set once. The bay stays reserved while the car drives in; the dashboard shows route arrows.
- **Completed:** the physical sensor reports `occupied` on a bay whose booking already has `matchedAt`; the reservation becomes `active=false`.
- A bay that is physically occupied **does not** consume a waiting (non-matched) booking. It is rejected at booking/arrival time instead.
- A repeat plate detection of the same en-route booking returns the same destination without re-publishing the arrival event.

### 4.4 Effective bay status

`SpotEventService.getEffectiveUpdate()` applies this priority:

```text
1. Physical "occupied"        → occupied, reservedPlate = null
2. Active reservation exists  → reserved, reservedPlate = plate
3. Otherwise                  → free
```

### 4.5 HTTP API reference

| Method | Path | Input | Result |
|---|---|---|---|
| `GET` | `/` | — | Dashboard HTML with five `SpotUpdate` rows |
| `POST` | `/register` | form: `spotNumber`, `plateNumber` | Redirect to `/`; flash success or error |
| `GET` | `/api/spots/events` | — | SSE stream |
| `POST` | `/api/arrivals/match` | JSON `{ "plateNumber": "..." }` | Assigned bay or error |
| `POST` | `/api/spot/update?spot=N` | JSON `{ "status": "free" \| "occupied" }` | Sensor update |
| `POST` | `/api/parking/status` | JSON `{ "status": "..." }` | **Legacy**, not used by firmware |

#### `POST /register`

Rejects with an error message when:

- the spot is not `SPOT-1`…`SPOT-5`;
- the normalized plate is empty;
- the bay is physically occupied;
- the bay already has an active reservation;
- the same plate already has an active reservation.

On success it stores the normalized plate, sets `active=true`, `matchedAt=null`, `reservedAt=now`, and publishes a live update.

#### `POST /api/arrivals/match`

Request:

```json
{ "plateNumber": "ba 12-pa 3456" }
```

Success `200`:

```json
{
  "reservationId": 42,
  "plateNumber": "BA12PA3456",
  "spotNumber": "SPOT-3",
  "matchedAt": "2026-11-03T12:00:00.123456"
}
```

| Case | Status |
|---|---|
| Missing/blank plate | `400` |
| No active booking | `404` |
| Multiple active bookings for the plate | `409` |
| Invalid stored bay | `409` |
| Assigned bay physically occupied | `409` |
| Valid match | `200` |

On the **first** successful match it saves `matchedAt`, publishes `spot-update`, `arrival-snapshot`, and `arrival-match`. Repeated matches are idempotent.

#### `POST /api/spot/update?spot=N`

Accepts only `N = 1…5` and `status = free | occupied`.

- Saves the physical state.
- On `occupied`, deactivates an active reservation **only if `matchedAt` is already set**.
- Publishes `spot-update` and a new `arrival-snapshot`.

Invalid spot/status returns `400`.

### 4.6 SSE contract

`GET /api/spots/events` sends:

| Event | Payload | When |
|---|---|---|
| `snapshot` | Array of five `SpotUpdate` | On connect |
| `arrival-snapshot` | Array of `ArrivalUpdate` | On connect and after every change |
| `spot-update` | One `SpotUpdate` | Sensor or booking change |
| `arrival-match` | One `ArrivalUpdate` | First successful gate match |

```json
// SpotUpdate
{ "spotNumber": "SPOT-2", "status": "reserved",
  "reservedPlate": "BA12PA3456", "lastUpdated": "2026-12-01T10:15:00" }

// ArrivalUpdate
{ "reservationId": 42, "plateNumber": "BA12PA3456",
  "spotNumber": "SPOT-2", "matchedAt": "2026-12-01T10:15:00.123456" }
```

`arrival-snapshot` is authoritative: an **empty array clears guidance**, which keeps reconnects and refreshes consistent.

### 4.7 Configuration (`application.properties`)

```properties
spring.datasource.url=jdbc:postgresql://localhost:5432/smart_parking
spring.datasource.username=postgres
spring.datasource.password=********
spring.jpa.hibernate.ddl-auto=update
spring.jpa.open-in-view=false
server.address=0.0.0.0
```

- `open-in-view=false` prevents long-lived SSE connections from holding a database connection.
- `0.0.0.0` is required so the ESP32 and phone/tablet on the hotspot can reach Spring.
- The database password is committed in plain text — externalize it before publishing.
- Tests use an isolated in-memory H2 database with `create-drop`.

---

## 5. ESP32 firmware

File: `parking_arduino/smartparking_with_sping/smartparking_all_spots/smartparking_all_spots.ino`

### 5.1 Pin map

| Function | GPIO |
|---|---|
| Ultrasonic TRIG | `5, 26, 2, 15, 13` (Spots 1–5) |
| Ultrasonic ECHO | `18, 25, 21, 22, 23` |
| Servo signal | `12` |
| LCD SDA | `32` |
| LCD SCL | `33` |
| LCD address | `0x27` (try `0x3F`) |

### 5.2 Gate geometry

```cpp
GATE_CLOSED_ANGLE = 90;
GATE_OPEN_ANGLE   = 180;
ENTRY_HOLD_MS     = 18000;  // 18 s after opening
EXIT_HOLD_MS      = 20000;  // 20 s after a departure
```

The servo is moved one degree at a time (18 ms opening, 22 ms closing) so the barrier does not snap.

### 5.3 Sensor logic

Every **1 second**, all five HC-SR04 sensors are read:

- occupied when `2 cm ≤ distance ≤ 10 cm`;
- `pulseIn` timeout is 8 ms (treated as far / free).

Each occupancy change must be seen **twice consecutively** before it is trusted. This debounce prevents one noisy echo from opening the gate.

### 5.4 Gate state machine

```mermaid
stateDiagram-v2
    [*] --> Closed
    Closed --> OpenEntry: GET /gate/open?spot=N
    Closed --> OpenExit: confirmed occupied to free
    OpenEntry --> Closed: 18 s elapsed
    OpenExit --> Closed: 20 s elapsed
    OpenEntry --> OpenEntry: departure detected, timer restarts
    OpenExit --> OpenExit: another departure, timer restarts
```

- Entry: the ESP32 replies `200` **before** moving the servo, then opens and holds for 18 s.
- Exit: when a bay transitions from occupied to free, the gate opens for 20 s. If it is already open, only the timer is reset — the servo is not moved again.
- If a gate cycle is active, `/gate/open` returns `409 Gate is already open`.
- Invalid or missing `spot` returns `400`.

### 5.5 LCD messages

Priority order:

| Condition | LCD |
|---|---|
| All five bays occupied | `Parking is full` |
| Gate opening for a reservation | `Welcome,` / `Go to spot N` |
| Idle | `Welcome to,` / `Virinchi Parking` |
| Boot | ` Smart Parking` / ` Initializing...` |

“Parking is full” is derived from the **instantaneous** sensor readings and has higher priority than the arrival message.

### 5.6 Status reporting to Spring

- Sends `POST /api/spot/update?spot=N` only when a bay’s state changes.
- Uses 1 s connect and read timeouts so a missing server cannot freeze the control loop.
- Failed sends are retried on later scans in round-robin order.
- Reporting is skipped if no device is associated with the hotspot.
- All full-lot detection and LCD updates run locally, so they still work if Spring is unreachable.

### 5.7 Libraries

- `WiFi.h`, `WebServer.h`, `HTTPClient.h`
- `ESP32Servo.h`
- `LiquidCrystal_I2C.h` + `Wire.h`

> The sketch currently still uses `LiquidCrystal_I2C`. The proposed `hd44780_I2Cexp` migration was discussed but **was not applied**. If the LCD shows only blocks, verify SDA/SCL wiring, contrast, and address, then consider that migration.

**Power:** an MG995 must not be powered from the ESP32 regulator. Use a separate 5–6 V supply with a common ground.

---

## 6. Python ANPR service

File: `smart parking_py/servo_code.py`

### 6.1 Configuration

```python
SPRING_SERVER_URL = "http://localhost:8080"
ESP32_GATE_URL    = "http://192.168.4.1:80/gate/open"
CAMERA_INDEX      = 0
FRAME_WIDTH       = 640
FRAME_HEIGHT      = 480
MIN_PLATE_LENGTH  = 4
OCR_CONFIDENCE_THRESHOLD = 0.35
PLATE_RETRY_SECONDS = 3
```

### 6.2 Pipeline

```text
Camera frame
  → grayscale
  → histogram equalization
  → Gaussian blur (3×3)
  → EasyOCR (English, CPU, low_text=0.3)
  → keep A–Z / 0–9, uppercase
  → reject < 4 chars or confidence < 0.35
  → per-plate 3-second retry throttle
  → POST /api/arrivals/match
  → if assigned and gate succeeds: GET /gate/open?spot=N
```

### 6.3 Safety behavior

- **Fail closed:** non-200 responses, malformed JSON, invalid `reservationId`, or a spot outside `SPOT-1…5` never open the gate.
- **Idempotent:** a reservation ID is remembered after a successful gate command, so repeated OCR frames do not re-open the gate.
- **Retry:** if the gate command fails, the same en-route reservation may be retried later.
- **No letter “correction”:** earlier code changed `B→8`, `S→5`, etc.; that corrupted real plates and was removed. Only punctuation/spacing is stripped, and Spring applies the same normalization.
- Camera and OCR are initialised only inside `main()`, so importing the module for tests does not touch hardware.

### 6.4 Dependencies

`opencv-python`, `easyocr`, `requests`. The repository does **not** contain a `requirements.txt` even though the README references one.

---

## 7. Web dashboard

File: `parking_spring/demo/src/main/resources/templates/index.html`

### 7.1 Physical layout mirrored on screen

Desktop and tablet:

```text
[ Spot 2 ]        [ Spot 3 ]
[ Spot 1 ]  road  [ Spot 4 ]
[Counter ]        [ Spot 5 ]
```

- Centre column: vertical driveway with animated lane markings.
- Phone layout keeps the same three-column structure, narrowing the driveway to **42 px**, so it stays vertical rather than becoming a horizontal row.
- Breakpoint: `720px`; reduced-motion preference disables animations.

### 7.2 Features

| Feature | Behaviour |
|---|---|
| Live status | SSE keeps bays current without refresh |
| Booking | Each free bay has an inline vehicle-number form |
| Status colours | Free = green, Reserved = amber, Occupied = red |
| Route guidance | Animated SVG path up the driveway, turning into the destination bay |
| Destination banner | “Vehicle X: follow the arrows… turn left/right into Spot N” |
| Full-lot banner | “Parking is full” when all five bays are `occupied` |
| Connection indicator | Connected / reconnecting |
| Input preservation | Repeated identical `free` events do not erase a plate being typed |
| XSS safety | Server data is inserted with `textContent`, never raw HTML |
| Accessibility | `role="status"`, `aria-current`, labelled inputs, reduced motion |

Route arrows are drawn from measured grid geometry, so they stay aligned at every screen size. Guidance is restored from `arrival-snapshot` after a refresh and cleared automatically when the car parks or the connection drops.

The full-lot banner counts **only physical occupancy**, so reserved bays do not make the lot look full.

---

## 8. End-to-end sequences

### 8.1 Booking

```mermaid
sequenceDiagram
    actor U as User
    participant B as Browser
    participant S as Spring
    participant D as PostgreSQL
    U->>B: Enter plate in a free bay
    B->>S: POST /register
    S->>S: validate spot, occupancy, duplicates
    S->>D: save reservation
    S-->>B: redirect + success message
    S-->>B: SSE spot-update / arrival-snapshot
    B->>B: bay turns amber reserved
```

### 8.2 Arrival and guidance

```mermaid
sequenceDiagram
    participant C as Python ANPR
    participant S as Spring
    participant B as Browser
    participant E as ESP32
    C->>S: POST /api/arrivals/match
    S->>S: match active plate, set matchedAt once
    S-->>C: 200 reservationId and spotNumber
    S-->>B: SSE spot-update + arrival-snapshot + arrival-match
    B->>B: draw arrows to SPOT-N
    C->>E: GET /gate/open?spot=N
    E-->>C: 200 reply before moving
    E->>E: open, LCD Go to spot N, hold 18 s
    Note over E: car drives in
    E->>S: POST /api/spot/update occupied
    S->>S: complete reservation
    S-->>B: SSE clears route
```

### 8.3 Departure

```mermaid
sequenceDiagram
    participant E as ESP32
    participant S as Spring
    participant B as Browser
    E->>E: bay occupied to free confirmed twice
    E->>E: open gate, hold 20 s
    E->>S: POST /api/spot/update free
    S-->>B: SSE spot-update
    B->>B: bay turns green, booking form returns
```

---

## 9. Configuration reference

| Setting | Location | Current value |
|---|---|---|
| Spring base URL (Python) | `servo_code.py` | `http://localhost:8080` |
| ESP32 gate URL | `servo_code.py` | `http://192.168.4.1:80/gate/open` |
| Spring URL (ESP32) | `smartparking_all_spots.ino` | `http://192.168.4.2:8080` |
| Hotspot SSID / password | ESP32 sketch | `SmartParking_ESP32` / `parking2026` |
| PostgreSQL URL | `application.properties` | `jdbc:postgresql://localhost:5432/smart_parking` |
| Server bind | `application.properties` | `0.0.0.0:8080` |
| Occupied threshold | ESP32 sketch | 10 cm |
| Entry / exit hold | ESP32 sketch | 18 s / 20 s |
| OCR confidence | Python | 0.35 |

---

## 10. How to run

### 10.1 Database

Start PostgreSQL and create/maintain the database `smart_parking`. Hibernate creates or updates the tables (`ddl-auto=update`).

### 10.2 Spring Boot

From the Spring project directory:

```powershell
cd parking_spring\demo
.\mvnw.cmd spring-boot:run
```

Open `http://localhost:8080` in a browser.

### 10.3 ESP32

Install `ESP32Servo` and `LiquidCrystal_I2C`, verify the hotspot settings and `springServer` IP, then upload the sketch. Connect the servo to an external supply with a shared ground.

### 10.4 Laptop network

Join the `SmartParking_ESP32` hotspot and confirm the laptop has been assigned `192.168.4.2`.

### 10.5 Python ANPR

Install the dependencies and start the recogniser:

```powershell
python -m pip install opencv-python easyocr requests
python "smart parking_py\servo_code.py"
```

### 10.6 Use

Book a bay on the dashboard, present the plate to the webcam, follow the arrows, and park.

---

## 11. Testing and validation status

| Area | Result |
|---|---|
| Spring Boot tests | **36 passing** / 0 failures (35 parameterised in `ArrivalFlowTests` + context load) |
| Python tests | **7 passing** (mocked camera, OCR, HTTP, gate) |
| ESP32 firmware | Compiles for `esp32:esp32:esp32`; ~84 % program storage |
| Browser behaviour | Verified previously across 320–1280 px widths, for route geometry, reconnect, full banner, and reduced motion |
| Physical hardware | **Not tested in automation**; ultrasonic calibration, servo travel, and LCD contrast require bench testing |

Test coverage includes normalisation, all five destinations, idempotent matching, duplicate/occupied/invalid rejections, booking-held-during-entry, sensor completion, read-only dashboard rendering, and SSE replay/clear behavior.

---

## 12. Known limitations and technical debt

### Correctness / hardware

1. Full-lot detection uses instantaneous readings; a single noisy echo can briefly toggle the LCD/banner. The gate trigger is debounced, but the full indicator is not.
2. `scanParkingSpots()` can block up to ~5 s when Spring is unreachable (five 1 s HTTP attempts). Gate close and incoming requests can be delayed by that amount.
3. While the servo opens, the control loop blocks for ~1.6 s, so the web server cannot answer during that window.
4. The LCD still uses `LiquidCrystal_I2C`; the `hd44780_I2Cexp` migration is not applied. “Only blocks” usually means wiring, contrast, or address issues.
5. Sensor threshold (10 cm) and servo angles must be calibrated per installation.
6. The comment in the sketch says `GATE_CLOSED_ANGLE = 90`, `GATE_OPEN_ANGLE = 180`; the physical horn must be mounted accordingly.

### Backend

7. No authentication or authorisation on booking, arrival, or sensor endpoints.
8. Reservations never expire; an abandoned booking keeps its bay amber indefinitely and blocks that plate from rebooking.
9. `/api/parking/status` is a risky legacy endpoint: sending `free` deactivates **all** active reservations. It is not used by the current firmware.
10. Concurrency protection is `synchronized` on single endpoints; it is not safe across multiple Spring instances.
11. No explicit database migrations or partial unique indexes; duplicate active plates/bays are prevented only in application code.
12. The dashboard has no cancellation or “my reservation” view.
13. `ReservationController`, `SpotStatusDto`, some repository methods, and `SpotStatus.reservedPlate` are dead or unused.
14. Database credentials are committed in `application.properties`.

### Python

15. OCR accuracy depends on lighting, angle, plate font, and camera focus. There is no plate-region detector before OCR.
16. `number_match.py` and `webcam_anpr.py` are explicitly marked **DO NOT USE** but remain in the repository.
17. No `requirements.txt`, `.env`, or configuration file for IP addresses and credentials.

### Documentation

18. Root `README.md` is outdated: it mentions Wi-Fi credentials rather than AP mode, SG90/MG90S instead of MG995, a `database.sql` and `requirements.txt` that do not exist, and does not describe SSE, route arrows, the full banner, or the 20 s exit gate.

---

## 13. Suggested next steps

1. Add a reservation expiry/cancellation flow.
2. Remove or secure the legacy `/api/parking/status` endpoint.
3. Externalise secrets and IP addresses into environment variables or a config file.
4. Add a proper `requirements.txt` and a firmware `config.h`.
5. Debounce the “Parking is full” indicator like the gate trigger.
6. Make the ESP32 HTTP loop non-blocking or reduce retry cost.
7. Complete the `hd44780_I2Cexp` LCD migration if blocks persist after wiring checks.
8. Rewrite the root README around the architecture, API, and run steps in this document.

---

## 14. Feature inventory (current)

- Real-time five-bay monitoring with SSE
- Inline reservation from each free bay
- Occupied / reserved / free visual states
- Physical-occupancy priority over reservations
- Automatic gate opening only for reserved plates
- Idempotent, fail-closed plate matching
- 18-second entry hold, 20-second exit hold
- Two-reading debounce on occupancy changes
- Local LCD destination guidance and idle message
- “Parking is full” on LCD and dashboard
- Animated route arrows matching the physical site plan
- Responsive desktop / tablet / phone layout
- Reconnect-safe guidance and live status
- Accessibility touches: status roles, reduced motion, labelled inputs
- Automated Spring and Python test suites
