# KEVA_7 펌웨어 릴리즈 노트

사내 PX4 포크(`Raphael0309/PX4-Autopilot`)의 KEVA_7 기체 전용 변경 이력입니다.
upstream PX4의 릴리즈 노트가 아닙니다.

---

## 2026-12-01 — VTOL 전용 특화 (1차): 비 VTOL 모듈 비활성화

| 항목 | 값 |
|---|---|
| 기준 PX4 | v1.16.2 |
| 대상 보드 | px4_fmu-v5 |
| 브랜치 | `dy7-data-sanitizer` |
| 빌드 검증 | **미완료** — WSL에서 `make px4_fmu-v5_default` 필요 |

### 배경

KEVA 기체는 VTOL 전용이며, 커스텀 GCS의 Airframe 화면에도 KEVA 기체만 노출하는
방향으로 결정되었습니다. 또한 암호화 로깅 적용을 위한 플래시 여유가 필요합니다
(직전 빌드 93.93%).

### 변경 사항

`boards/px4/fmu-v5/default.px4board` 에서 아래 네 항목을 제거했습니다.

```
CONFIG_MODULES_ROVER_POS_CONTROL
CONFIG_MODULES_UUV_ATT_CONTROL
CONFIG_MODULES_UUV_POS_CONTROL
CONFIG_MODULES_SIMULATION_SIMULATOR_SIH
```

네 항목의 Kconfig 기본값은 모두 `n` 이므로 줄 삭제가 곧 비활성화이며,
`make px4_fmu-v5_default boardconfig` 로 재저장해도 유지됩니다.

`CONFIG_MODULES_SIMULATION_SIMULATOR_SIH` 는 Kconfig에서 아래 네 모듈을
`select` 하므로 함께 빠집니다.

```
MODULES_SIMULATION_PWM_OUT_SIM
MODULES_SIMULATION_SENSOR_BARO_SIM
MODULES_SIMULATION_SENSOR_GPS_SIM
MODULES_SIMULATION_SENSOR_MAG_SIM
```

제거되는 모듈 8종, ROMFS에서 함께 빠지는 airframe 11종:

| 가드 | 제외되는 airframe |
|---|---|
| `ROVER_POS_CONTROL` | 59000, 59001 |
| `UUV_ATT_CONTROL` | 60000, 60001, 60002 |
| `SIMULATION_PWM_OUT_SIM` | 1001, 1002, 1100, 1101, 1102, 1103 (HIL/SIH) |

### 영향 및 주의

- **HITL·SIH 벤치 시험이 불가능해집니다.** 비행제어기만으로 모의 비행하는 용도가
  필요해지면 `CONFIG_MODULES_SIMULATION_SIMULATOR_SIH` 를 다시 켜야 합니다.
  SITL(`px4_sitl_default`)은 별도 보드 설정이므로 영향이 없습니다.
- `rc.vehicle_setup` 의 rover/uuv/airship 분기는 `$VEHICLE_TYPE` 기준이고 해당
  airframe이 ROMFS에서 빠지므로 분기에 진입하지 않습니다. `rc.rover_apps` 등
  스크립트 파일 자체는 ROMFS에 남습니다(수백 바이트, 차후 정리 대상).
- VTOL generic airframe(13000/13030/13100/13200)은 **의도적으로 유지**합니다.
  실기체 벤치 비교 기준 및 신규 airframe 작성 시 부모 템플릿으로 필요합니다.
  단 이 때문에 `airframes.xml` 에 비 KEVA 기체가 포함되므로, GCS 번들용 XML은
  추출 단계에서 필터링해야 합니다(Phase 2-1).
- `CONFIG_BOARD_CONSTRAINED_FLASH` 는 **켜지 않습니다.** 켜면 ROMFS 임베드
  메타데이터가 빠지고 `component_general.json` 의 URI가 PX4 공용 AWS S3로
  폴백되는데, 포크 펌웨어 파일은 거기에 없습니다. GCS에서 `DSAN_*` 파라미터
  메타데이터가 깨지고, 야전 장비가 외부망으로 나가려 하는 문제가 생깁니다.

---

## 2026-11-05 — 데이터 자동 소거 기능 및 보안 airframe 추가

| 항목 | 값 |
|---|---|
| 기준 PX4 | v1.16.2 |
| 대상 보드 | px4_fmu-v5 (추후 fmu-v6x-rt 이전 예정) |
| 브랜치 | `dy7-data-sanitizer` |
| 커밋 | `874ec4f` |
| 태그 | `v1.16.2-1.0.0` (PX4 1.16.2 / Vendor 1.0.0) |
| 빌드 검증 | 완료 (2026-11-05, `px4_fmu-v5_default`) |
| 플래시 사용 | FLASH_AXIM 1,939,012 B / 2,016 KB — **93.93%** |
| 통합 검증 | 완료 (실기체 FMU-v5, 2026-11-05) |

### 배경

고객 요구사항:

> 통신두절 5초 경과되어 자동복귀모드로 전환 시부터 60분 이내 기체 전원 미차단 시
> 자료 자동 삭제 (비행 로그 & 항로)

포획 대비 데이터 소거(anti-capture data sanitization) 기능입니다. PX4에 기본
제공되지 않아 전용 모듈로 구현했습니다.

### 변경 사항

#### 1. airframe 구조 변경 — 표준/보안 2종

기체 튜닝을 한 곳에서만 관리하기 위해 상속 구조를 적용했습니다.

```
13001_KEVA_7_vtol_standard     기체 튜닝 전체 (로터 배치, PID, TECS, PWM 매핑)
   │                            COM_DLL_EXCEPT 1 — Mission 모드 DLL 무시 (고객 기본)
   │
   └─ 13002_KEVA_7_vtol_secure  13001을 소싱 후 차이점만 오버라이드
```

`param set-default`는 나중 호출이 앞선 값을 덮어쓰므로
(`parameters.cpp` → `param_set_default_value()` → `runtime_defaults.store()`)
상속 후 오버라이드가 성립합니다. upstream에도
`60001_uuv_hippocampus` → `60000_uuv_generic` 선례가 있습니다.

**앞으로 기체 튜닝은 13001만 수정하면 양쪽에 반영됩니다.**

기체 선택:

```sh
param set SYS_AUTOSTART 13001   # 표준
param set SYS_AUTOSTART 13002   # 보안 (소거 기능 활성)
param save
reboot
```

#### 2. 신규 모듈 `src/modules/data_sanitizer`

| 동작 | 내용 |
|---|---|
| 트리거 | `failsafe_flags.gcs_connection_lost` **AND** `nav_state == AUTO_RTL` |
| 취소 | 데이터링크 복구 시 (`DSAN_CANCEL`) |
| 대기 | `DSAN_DELAY` 분, 단조 시계(`hrt_absolute_time`) 기준 |
| 소거 순서 | `.ulge` 키 영역 → 로그 파일 → dataman → 기타 SD 파일 → (선택) 원시 블록 |
| 보존 | 파라미터·캘리브레이션 (FRAM, SD와 분리) |
| 감사 기록 | `DSAN_WIPE_CNT`, `DSAN_WIPE_TS` (FRAM 저장, SD 소거 후에도 잔존) |

트리거에 `AUTO_RTL` 조건을 AND로 건 이유는 저전압·지오펜스·조종사 조작으로 인한
RTL과 구분하기 위함입니다.

소거는 암호화 키 영역부터 처리합니다. 도중에 전원이 끊겨도 그 시점 이후로는
로그가 복호화 불가 상태로 남습니다.

파일 I/O는 자체 태스크에서 `SCHED_PRIORITY_DEFAULT - 30` 으로 돌리고 64KB마다
yield합니다. 소거 중에도 기체가 비행 중일 수 있어 SDIO 버스와 CPU를 독점하지
않도록 했습니다.

#### 3. 신규 파라미터

| 파라미터 | 기본값 | 설명 |
|---|---|---|
| `DSAN_EN` | 0 | 기능 활성화 (13002에서 1) |
| `DSAN_DELAY` | 60 | RTL 진입 후 소거까지 대기 시간 (분) |
| `DSAN_CANCEL` | 1 | 링크 복구 시 카운트다운 취소 |
| `DSAN_SCOPE` | 7 | 비트 0 로그 / 1 dataman / 2 기타 SD / 3 원시 블록 |
| `DSAN_DRYRUN` | 1 | **시험용. 1이면 아무것도 삭제하지 않음** |
| `DSAN_WIPE_CNT` | 0 | 소거 실행 횟수 (감사 기록) |
| `DSAN_WIPE_TS` | 0 | 마지막 소거 시각, GPS UTC 초 (감사 기록) |

13002에서 함께 설정되는 failsafe 파라미터:

```sh
COM_DLL_EXCEPT 0    # Mission 모드 예외 해제
COM_DL_LOSS_T  5    # 통신두절 판정 5초 (이 파라미터의 최소 허용값)
NAV_DLL_ACT    2    # Return
COM_FAIL_ACT_T 0    # Hold 경유 없이 즉시 RTL
```

#### 4. 13001 정리

- `param set-default SYS_AUTOSTART 13001` 삭제 — 순환 참조이며 무의미
- `CA_ROTOR4_KM` 0.05 → 0 — 푸셔가 자세 제어 토크에 기여하지 않도록
- `PWM_MAIN_FUNC4` 미할당 사유 주석 추가 (PWM resolution 이슈, 서보는 MAIN5 결선)

#### 5. 빌드·기동 등록

- `boards/px4/fmu-v5/default.px4board`: `CONFIG_MODULES_DATA_SANITIZER=y`
- `ROMFS/px4fmu_common/init.d/rcS`: `DSAN_EN > 0` 일 때만 모듈 기동

13001로 운용하는 기존 고객 펌웨어는 `DSAN_EN` 이 0이라 모듈이 기동하지 않으므로
영향이 없습니다.

---

## 검증 절차

### 빌드

```bash
make px4_fmu-v5_default
```

ROMFS 반영 확인:

```bash
ls build/px4_fmu-v5_default/etc/init.d/airframes/ | grep 1300
grep -A3 "13002" build/px4_fmu-v5_default/etc/init.d/rc.autostart
```

### 통합 검증 결과 (2026-11-05, 실기체 FMU-v5)

| 확인 항목 | 결과 |
|---|---|
| 빌드 `px4_fmu-v5_default` | 성공 |
| 버전 (`ver all`) | PX4 1.16.2 / Vendor 1.0.0 |
| ROMFS 13000·13001·13002 포함 | 확인 |
| `rc.autostart` 13002 블록 생성 | 확인 |
| 13002 → `data_sanitizer status` | `IDLE`, dry run 1, scope 0x07 |
| 13002 → `DSAN_EN` | 1 |
| 13002 → `COM_DLL_EXCEPT` | 0 (13001의 1을 오버라이드) |
| 13002 → `NAV_DLL_ACT` | 2 |
| 13001 → `data_sanitizer status` | `not running` |
| 13001 → `COM_DLL_EXCEPT` | 1 (원래 값으로 복귀) |

13001·13002를 오가며 양방향으로 확인했습니다. 상속 구조가 설계대로 동작하며,
13001로 운용하는 기존 고객 펌웨어에는 영향이 없습니다.

### 기능 시험 (SITL → 벤치 → 비행 순)

아래는 아직 수행하지 않은 항목입니다. 지상 disarm 상태에서는 RTL로 진입하지
않아 트리거 조건이 성립하지 않으므로, 상태 머신 검증은 SITL에서 해야 합니다.

1. **SITL, dry run** — `DSAN_DELAY 1`, `DSAN_DRYRUN 1`. GCS 연결을 끊어 RTL을
   유발하고 `data_sanitizer status` 로 카운트다운 확인. 콘솔에
   `[dry run] would destroy ...` 목록이 나오는지 확인.
2. **SITL, 취소 경로** — 카운트다운 중 GCS 재연결 시 IDLE 복귀 확인.
3. **벤치, dry run** — 실기체 FMU-v5에서 1~2 반복.
4. **벤치, 실제 소거** — `DSAN_DRYRUN 0`. 소거 후 SD카드를 PC에서 복구 도구로
   열어 복구 불가 확인.
5. **파라미터 보존** — 소거 후 `param show CAL_*` 로 캘리브레이션 잔존 확인.
6. **감사 기록** — `param show DSAN_WIPE_CNT`, `DSAN_WIPE_TS`.
7. **비행 시험** — 실제 통신 두절 시나리오.

---

## 알려진 제약

### 소거 보증 수준 — 제안서 작성 시 주의

SD카드 내부 FTL(wear levelling)이 논리 블록을 물리 블록에 재배치하므로,
**논리 레벨 덮어쓰기는 물리적 소거를 보장하지 않습니다.** 플래시 칩을 직접 읽는
포렌식에는 취약합니다.

하드 보증은 **암호화 로깅 + 래핑된 키 파괴** 경로에서만 나옵니다. 현재 빌드에는
암호화 로깅이 아직 적용되지 않았습니다(아래 "향후 작업" 참조).

제안서·시험성적서에는 "완전 소거"가 아니라 **"암호학적 소거(cryptographic
erasure)"** 로 기술하고 한계를 명시해야 합니다. 제3자 검증 요구 시 분쟁 소지가
됩니다.

### 원시 블록 덮어쓰기(`DSAN_SCOPE` 비트 3)

- 파일시스템을 파괴합니다. 재사용 전 포맷 필요
- FMU-v5의 SD 쓰기 속도상 32GB 카드는 **60분 안에 끝나지 않습니다**
- 요건을 맞추려면 카드 용량을 8GB 이하로 제한할 것
- 기본값 `DSAN_SCOPE 7` 에는 포함되어 있지 않음

### QGC Airframe 화면

13001·13002는 QGC 내장 `AirframeFactMetaData.xml` 에 없는 커스텀 ID입니다.
**QGC에서 Airframe 설정 화면을 여는 것만으로 `SYS_AUTOSTART` 가 0으로
초기화됩니다.** (2026-10-27 확인)

운용 시 Airframe 화면에 진입하지 마십시오. 기체 선택은 Parameters 탭에서
`SYS_AUTOSTART` 를 직접 설정합니다. 근본 해결은 사내 QGC 빌드 시 PX4 빌드
산출물 `airframes.xml` 을 주입하는 것입니다.

### 전원 차단 시 데이터 보존

요구사항 설계상 전원을 차단하면 타이머가 소멸하고 데이터가 보존됩니다. 기체를
습득한 쪽이 즉시 전원을 차단하면 소거가 일어나지 않습니다. 고객이 이 점을
인지하고 수용한 상태입니다(아군 회수 시 전원 차단 전제).

### 플래시 여유 부족

`px4_fmu-v5_default` 빌드가 FLASH_AXIM를 93.93% 사용합니다(약 125KB 여유).

**암호화 로깅을 추가할 공간이 부족할 가능성이 높습니다.** PX4 문서도 crypto가
플래시를 많이 쓰며 다수 빌드가 이미 최대 용량에 근접해 있다고 명시합니다.
암호화 로깅은 소거 기능의 하드 보증을 담당하므로 포기하기 어렵습니다.

VTOL 전용 기체이므로 아래 모듈은 `boards/px4/fmu-v5/default.px4board` 에서
꺼서 용량을 확보할 수 있습니다.

```
CONFIG_MODULES_ROVER_DIFFERENTIAL=n
CONFIG_MODULES_ROVER_ACKERMANN=n
CONFIG_MODULES_ROVER_MECANUM=n
CONFIG_MODULES_AIRSHIP_ATT_CONTROL=n
CONFIG_MODULES_UUV_ATT_CONTROL=n
CONFIG_MODULES_UUV_POS_CONTROL=n
CONFIG_MODULES_SIMULATION_SIMULATOR_SIH=n
```

FMU-v6X-RT(i.MX RT1176)로 이전하면 이 제약은 해소됩니다.

---

## 향후 작업

- [x] `make px4_fmu-v5_default` 빌드 검증 (2026-11-05 완료)
- [x] 실기체 통합 검증 — 모듈 기동, 13001/13002 오버라이드 양방향 (2026-11-05 완료)
- [ ] SITL 상태 머신 검증 — 트리거·취소·카운트다운 (SITL용 airframe 필요)
- [x] 비 VTOL 모듈 비활성화 (ROVER/UUV/SIH, 2026-12-01) — 빌드 검증 대기
- [ ] 위 변경 후 플래시 사용률 재측정 (직전 93.93%)
- [ ] 암호화 로깅 적용 — `boards/px4/fmu-v5/cryptotest.px4board` 참고,
      `CONFIG_BOARD_CRYPTO` / `CONFIG_DRIVERS_STUB_KEYSTORE` /
      `CONFIG_DRIVERS_SW_CRYPTO`, 사내 RSA2048 키 생성 및 관리 절차 수립
- [ ] PX4 event ID 등록으로 소거 이벤트를 GCS에 전달 (현재 `PX4_INFO` 만이라
      GCS로 아무것도 가지 않음). 육군 감사 로그 요구사항과 직결되며 커스텀 GCS
      쪽 표시·기록 작업의 선행 조건
- [ ] `/dev/mmcsd0` 노드명 실기체 확인
- [ ] 세션 대칭키를 SD가 아닌 내장 플래시에 저장하는 강화 설계 검토
- [ ] FMU-v6X-RT 이전 시: `cryptotest.px4board` 를 해당 보드로 복사, 블록
      디바이스 노드명 재확인. 모듈 코드 자체에는 STM32 의존성 없음.
      i.MX RT1176은 플래시가 넉넉해 crypto 용량 문제는 해소될 전망
- [ ] 암호화 모듈 포함 시 수출 통제 분류 확인 (대상 시장별)
- [ ] GCS 번들용 `airframes.xml` 추출 파이프라인 — `make airframe_metadata` 결과를
      KEVA 기체만으로 필터링해 커스텀 QGC의 `custom.qrc` 에서 오버라이드 (Phase 2-1)
- [ ] 15kg급 airframe 추가 — ID 확정 후 GCS 메타데이터 재생성 필요

---

## 이력

| 날짜 | 커밋 | 내용 |
|---|---|---|
| 2026-12-01 | `1599b35` | VTOL 전용 특화 1차 — 비 VTOL 모듈 8종·airframe 11종 제외 |
| 2026-11-05 | `874ec4f` | `v1.16.2-1.0.0` — 데이터 소거 모듈, 13002 보안 airframe, 13001 정리. 빌드·통합 검증 완료 |
| 2026-10-27 | `2a0798f` | KEVA_7 airframe(13001) 최초 작성, FMU-v5 빌드·포팅 |
