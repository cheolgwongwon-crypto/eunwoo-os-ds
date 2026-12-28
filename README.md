# 🐧 EUNWOO-OS DS v1.0.0 — 민트 'ㅌ' 미니멀 커널 + `ewsh 1.0`

**권은우의 커펌 화이트 닌텐도 DSi(TWiLight Menu++)에서 진짜로 부팅하는 자작 Linux-스타일 미니 OS!**
`libnds v2.0.0(calico)` + `libfat` + 검증된 `tickGetCount()` 안전 아키텍처(트레버 비트/펫/더비 DS와 동일) 위에
**Fuzix · xv6 에서 영감을 받은 100% 자작 no-MMU C 마이크로커널**과 **bash 호환 서브셋 셸 `ewsh`** 를 통째로 C99로 새로 썼습니다.

> ⚠️ **정직 고지 (honest note)**
> - 이 OS는 **EtchedPixels/FUZIX 업스트림이나 xv6의 바이너리 포팅이 아닙니다.** Fuzix/xv6의 고전 구조(`proc[]` 프로세스 테이블 + 협조적 스케줄러, 번호가 붙은 syscall ABI, inode + fd 계층)를 **67 MHz ARM946E-S DSi 안에서 눈에 보이게 재현한 자작 마이크로커널**입니다. 부팅 화면과 `/proc/version` 에도 `fuzix/xv6-inspired no-MMU microkernel` 이라고 솔직히 적혀 있습니다.
> - 외부 ARM Linux ELF 바이너리는 실행하지 않습니다. `ewsh` 스크립트(`sh file.sh`, `./script.sh`)와 내장 명령 60종, bash 서브셋 스크립트가 돌아갑니다.
> - DSi에 **RTC(실시간 시계)가 없어서** `date`, uptime, 파일 시각은 모두 부팅 후 경과 시간(60Hz jiffies) 기준입니다.

---

## 📸 미리보기 (2× 확대)

| | |
|---|---|
| ![boot + neofetch](docs/previews/01_boot_neofetch.png) **01. 부팅 완료 + `neofetch` 민트 ㅌ + QWERTY 키보드** | ![bash script](docs/previews/02_bash_script.png) **02. 진짜 bash 스크립트: `for`/`if`/`$((...))`/파이프** |
| ![proc ps ls](docs/previews/03_proc_ps_ls.png) **03. `ls -la`, `cat /proc/cpuinfo`, `ps`** | ![sym keyboard](docs/previews/04_sym_keyboard.png) **04. `SYM` 기호 키보드 + 파이프라인 타이핑** |
| ![gold 420](docs/previews/05_gold_420_mode.png) **05. `420` GOLD 터미널 이스터에그** | ![boot splash](docs/previews/06_boot_splash.png) **06. 부팅 스플래시 (민트 ㅌ + 진행바)** |

---

## ✨ 한눈에 보는 기능

### 1. 커널 (`source/kernel.c`) — Fuzix/xv6-inspired
| 구성 | 내용 |
|---|---|
| **`proc[]` 프로세스 테이블** | `pid`, `ppid`, `state`(**UNUSED / RUNNING / RUNNABLE / SLEEPING**), `name`, `ticks`, `mem_bytes`, `loops`, `prio` — `init(1)` `kworker(2)` `vblankd(3)` `ewsh(4)` `sdwatch(5)` 5개 프로세스가 살아 움직입니다. |
| **협조적 라운드로빈 스케줄러** | 매 60Hz tick 마다 `RUNNABLE`/`RUNNING` 프로세스를 골라 `RUNNING` 으로 만들고, 이전 프로세스는 `RUNNABLE` 로 내립니다. `ps` / `top` / `/proc/tasks` 에서 상태가 실제로 바뀌는 걸 볼 수 있습니다. |
| **번호 syscall ABI (16종)** | `1 SYS_OPEN` `2 SYS_READ` `3 SYS_WRITE` `4 SYS_CLOSE` `5 SYS_STAT` `6 SYS_MKDIR` `7 SYS_UNLINK` `8 SYS_PIPE` `9 SYS_CHDIR` `10 SYS_GETPID` `11 SYS_PS` `12 SYS_SLEEP` `13 SYS_BEEP` `14 SYS_GETTIME` `15 SYS_RENAME` `16 SYS_LIST` |
| **실시간 syscall 카운터** | syscall 번호별 호출 수·에러 수를 세고 `/proc/syscalls` 와 `syscalls` 명령으로 출력합니다. `syscalls reset` 으로 0부터 다시 셀 수 있습니다. |
| **`strace` 링 버퍼** | `strace on` → 이후 syscall 32개를 `{nr, pid, ret}` 로 기록, `strace` 로 표 형태 출력, `strace off` / `strace clear`. |
| **inode + fd 계층** | inode 테이블(128개) + 권한 비트(`drwxr-xr-x` / `-rw-r--r--` / `-rwxr-xr-x`) + **link count**(디렉터리 = 2 + 하위 디렉터리 수, 파일 = 1) + `/proc/inodes` (사용/빈 inode, 종류별 수, 힙 통계, ino/mode/nlink/size/path 표) |
| **fd 테이블 + 파이프** | fd 32개, `SYS_PIPE` 로 커널 파이프 8개(2KB 버퍼) 생성 → `ewsh` 파이프라인(`cmd1 \| cmd2 \| cmd3 \| cmd4`)이 **진짜 커널 파이프**를 통과합니다. |
| **ramfs (48KB 커널 힙)** | first-fit + 병합(coalesce) 블록 할당기. 파일 쓰기/덮어쓰기/추가/삭제, 공간 부족 시 `ENOSPC: No space left on device`. |
| **procfs (`/proc`, 7개 파일)** | `cpuinfo`, `meminfo`, `uptime`, `version`, `tasks`, `syscalls`, `inodes` — 읽을 때마다 라이브 DS 상태로 생성 |
| **devfs (`/dev`)** | `null` (쓰기 버림/읽기 EOF), `random` (xorshift 바이트), `speaker` (**`echo 440 > /dev/speaker` → DS PSG로 440Hz 비프!** `echo A4 > /dev/speaker` 노트 이름도 지원) |
| **`/sd` (libfat 브리지)** | SD카드가 있으면 `/sd` 에서 진짜 파일 읽기/쓰기/목록/rm/mkdir 가능. SD가 없으면 부팅 때 `[warn] no SD -> RAM mode` 로 우아하게 떨어져 RAM 모드로 동작합니다. |
| **`420` GOLD 모드** | 커널 플래그 하나로 터미널 팔레트· 상태바· 키보드가 골드로! 7음 PSG 징글이 함께 울립니다. |

### 2. 셸 `ewsh 1.0` (`source/shell.c`, `source/builtins.c`) — bash 서브셋
- **어휘/파싱/실행**: 순수 C99 렉서 + 재귀 하강 실행기. 주석 `#`, 작은/큰따옴표, `\` 이스케이프, 줄 이음(`\`+개행)
- **변수**: `NAME=value`, `$NAME`, `${NAME}`, `$?`, `$#`, `$0`~`$9`, `$*`, `$@`, `$$`, `export`, `unset`, `env`
- **산술 확장**: `$(( expr ))` — `+ - * / %`, 괄호, 단항 `- + !`, 비교 `< <= > >= == !=`, 논리 `&& ||`, 변수(`i`, `$i`), `0x` 16진수. 0 나눗셈은 오류 메시지로 안전 처리
- **명령 치환**: `$(cmd)` 중첩 지원, 백틱 `` `cmd` ``, 결과의 화이트스페이스 필드 분리(bash식)
- **연결**: `;`, `&&`, `||`, 파이프 `|` (최대 4단계, **커널 `SYS_PIPE`** 사용)
- **리다이렉션**: `>`, `>>`, `<` — ramfs 와 `/sd` 모두 지원, fd 레벨 `SYS_OPEN/SYS_WRITE` 로 처리
- **조건문**: `if cond; then ... elif ... else ... fi`, `[ ... ]` / `test` (`-f -d -e -x -s -z -n`, `= != -eq -ne -lt -le -gt -ge`, `!`)
- **반복문**: `for v in ...; do ... done` (`$(seq 3)` 필드 분리 포함, 위치 인자 순회 포함), `while cond; do ... done`, `break`, `continue`
- **함수/스크립트/별칭**: `name() { ... }` · `function name { ... }` (인자 `$1..$9`, `$#`, 재귀 깊이 제한), `sh file.sh` / `bash file.sh` / `bash -c '...'` / `source file.sh` / `. file.sh`, 실행권한 있는 스크립트 직접 실행 (`./demo_loop.sh`), `alias` / `unalias`
- **안전장치**: 스크립트 3KB, 토큰 448개, 중첩 4단계, 함수 깊이 6, `while` 3000회 제한 — **어떤 나쁜 스크립트도 DSi를 얼지 않게** 합니다.

#### 내장 명령 60종
```
ls cd pwd mkdir touch rm cp mv cat echo printf grep head tail wc sort uniq seq
expr tr cut uname whoami hostname date uptime free df ps top clear history help
man which true false sleep exit reboot neofetch hexdump xxd beep calc trevor 420
env export unset alias unalias sh bash source . syscalls strace test [
```
- `ls [-l] [-a] [-la] [-1]` — 색상(디렉터리 시안, 실행파일 민트), 다중 컬럼, `-l` 에 모드·nlink·크기·시각
- `grep [-i] [-n] [-v] [-c]`, `head/tail [-n N]`, `wc [-l] [-w] [-c]`, `sort [-r] [-n]`, `uniq [-c]`, `cut -d D -f LIST | -c LIST`, `tr [-d] SET1 [SET2]`, `seq A [INC] B`, `printf` (`%s %d %03d %x %c %%` + escapes)
- `neofetch` — **민트 `ㅌ`(tieut) ASCII 아트** + 라이브 스펙 (OS, Kernel, Uptime, Procs, Syscalls, Shell, Display, CPU, Memory, Heap, SD, Theme, Inodes)
- `trevor` — 민트 피클 트래버 인사 이스터에그
- `420` — GOLD 모드 토글 (다시 치면 민트로 복귀)
- `beep 440 200` / `beep C5` — DS PSG 하드웨어 톤
- `hexdump [-C]` / `xxd` — 8바이트/줄 + ASCII 컬럼
- `calc` / `expr` — 정수 계산기 (`calc '(1+2)*3 - 4'` → 5)

#### bash 호환성 한계 (솔직하게)
지원하지 않는 것: 배열/`case`/heredoc(`<<`)/globbing(`*` 확장)/`((i++))` 산술 명령/`${VAR:-기본값}`/백그라운드 `&` 잡 컨트롤/`grep` 정규식/`sed` `awk`/좌우 커서 이동 편집(입력은 끝에서 추가·백스페이스만). `printf`/`tr`/`cut` 은 기본 기능만 지원합니다. `echo x > /dev/null`, `2>/dev/null` 같은 fd 번호 리다이렉션은 지원하지 않습니다(오류 메시지는 항상 화면으로).

### 3. UI (`source/os.c`)
- **위 화면 (256×192)**: **42열 × 23행** 5×7 모노스페이스 TTY, **160줄 스크롤백 링 버퍼**, 오른쪽 스크롤바, 상태바(`EUNWOO-OS DS v1.0` · `UP MM:SS` · 힙 여유 KB · `SD`/`RAM` · 프로세스 수 `T5`), 민트 프롬프트 `eunwoo@dsi:~$`, 깜빡이는 블록 커서
- **Linux 스타일 부팅 시퀀스 (~1.5초, 아무 키/터치로 스킵 가능)**: `ARM946E-S @ 67 MHz` → `VFS: ramfs mounted on /` → `procfs mounted on /proc (7 files)` → `devfs mounted on /dev` → `libfat: /sd mounted` 또는 `[warn] no SD -> RAM mode` → `PSG audio ready (/dev/speaker)` → `proc[]: 5 procs` → `loading /home/eunwoo/.bashrc` → `eunwoo@dsi login: eunwoo (auto)` → `.bashrc` 자동 실행(`bashrc loaded - hi eunwoo!`)
- **아래 화면: 풀 터치 QWERTY 키보드**
  - 퀵바(7키): **`TAB`**(명령·경로 자동완성) · **`CTRL+C`**(줄 취소) · **`UP`/`DN`**(히스토리 32개) · **`|`**(` | ` 삽입) · **`>`**(` > ` 삽입) · **`$`**
  - 행: `1-0` / `qwertyuiop` / `asdfghjkl` / `SHIFT` `zxcvbnm` `BKSP` / `SYM` `,` `SPACE` `.` `ENTER`
  - **`SYM` 레이어**: bash 필수 기호 31종 `| > < $ = ; & ( ) [ ] { } " ' # / - _ + * ~ . , : ! ? \` \ %` + 매크로 `&&` `||` `$?` `$#` `$((` `))`
  - **`SHIFT` 레이어**: 대문자 + 숫자열이 `! @ # $ % ^ & * ( )` 로
- **물리 버튼**: `A`=TAB · `B`=CTRL+C · `START`=Enter · `SELECT`=SYM 전환 · `X`=SHIFT 전환 · `Y`=화면 지우기 · `L/R`=스크롤백 페이지 업/다운 · `↑/↓`=히스토리 · `←/→`=스크롤 한 줄
- **TAB 자동완성**: 첫 단어는 내장 명령 60종 + `/bin` 목록 + 사용자 함수 + 별칭; 나머지 단어는 ramfs/`/sd` 경로(디렉터리엔 `/` 자동, 고유하면 공백 추가, 여러 개면 공통 접두사까지 채우고 후보 나열)
- **`exit`** = logout 후 자동 재로그인, **`reboot`** = 소프트 리부트(커널 재초기화 + ramfs 초기화 + 부팅 애니메이션 다시)

---

## 🗂 저장소 구조
```
eunwoo-os-ds/
├── Makefile                 devkitARM + libnds v2 표준 Makefile (TARGET eunwoo-os-ds)
├── source/
│   ├── kernel.h / kernel.c  proc[]·스케줄러·syscall ABI·fd·inode·ramfs·procfs·devfs·SD 브리지
│   ├── shell.h / shell_int.h / shell.c   ewsh 렉서·확장·산술·실행기·완성·히스토리
│   ├── builtins.c           내장 명령 60종
│   ├── os.h / os.c          TTY 콘솔·부팅·터치 키보드·프롬프트·420 테마
│   ├── gfx.h / gfx.c / font.h   소프트웨어 렌더러(256×192 BGR555) + 5×7 폰트
│   └── main.c               NDS 하드웨어 계층(MODE_5_2D+Bmp16, DMA VBlank, calico tick, PSG, libfat)
├── tools/
│   ├── preview.c            호스트 자동 테스트(328 checks) + 스크린샷 + fuzz 하네스
│   ├── ppm2png.py           PPM(256×384) → 2× PNG 변환
│   └── nds_stub/            호스트에서 main.c 를 경고 검사하기 위한 <nds.h>/<fat.h> 스텁
├── ci/build.yml             GitHub Actions 워크플로 템플릿(.github/workflows/main.yml 로 복사)
└── docs/previews/           미리보기 PNG 6장
```

## 🧠 메모리 사용 (대략, 정적 BSS)
- `Kernel` ≈ 80KB (ramfs 힙 48KB + 노드 128개 + fd 32 + 파이프 8×2KB + proc/syscall 테이블)
- `Shell` ≈ 43KB (실행 슬롯 5개 × ~6KB, 변수/함수/별칭/히스토리/캡처 버퍼)
- `Os` 콘솔 링 160줄 ≈ 14KB, 프레임버퍼 2 × 96KB (`main.c`) → 전체 ≈ 350KB (DS 메인 RAM 4MB의 9% 미만)

## 🛡 실기(DSi) 안전 아키텍처 — 검증된 패턴 그대로
- `powerOn(POWER_ALL_2D)` → `videoSetMode(MODE_5_2D)` / `videoSetModeSub(MODE_5_2D)` → `vramSetBankA(VRAM_A_MAIN_BG)` / `vramSetBankC(VRAM_C_SUB_BG)` → `bgInit(3, BgType_Bmp16, BgSize_B16_256x256, 0, 0)` (위·아래 동일) → `lcdMainOnTop()`
- 모든 그리기는 32바이트 정렬 RAM 프레임버퍼(16비트 BGR555)에만 하고, `DC_FlushRange` 후 VBlank 에서 32비트 DMA 로 VRAM 에 복사
- **하드웨어 타이머 2/3 절대 안 건드림** — `libnds v2(calico)` 소유. 60Hz 실시간 클럭은 `tickInit()` + `tickGetCount()` (523,655Hz) 를 Q8 고정소수점으로 VBlank 프레임(59.8261Hz)에 환산 (TREVOR BEAT DS v1.1.2 와 동일한 catch-up 방식, 1..6프레임 클램프)
- 오디오는 `soundPlayPSG` / `soundKill` (PSG 채널 8..13)만 사용, `for (i=0;i<16;i++)` 초기화 및 종료 시 `soundDisable()`
- 메인 루프는 `while (pmMainLoop())` — calico 가 덮개 수면·전원 버튼·소프트 리셋을 처리
- SD 는 `fatInitDefault()` 실패 시에도 RAM 모드로 정상 동작 (절대 크래시 없음)

## 🔨 빌드 & 테스트

### 1) 호스트에서 로직 검증 + 미리보기 (devkitARM 없이)
```bash
# zig cc 사용 예 (gcc 도 동일)
zig cc -O2 -std=c99 -Wall -Wextra -Werror -Isource -o preview \
  tools/preview.c source/kernel.c source/shell.c source/builtins.c source/os.c source/gfx.c
zig cc -O2 -std=c99 -Wall -Wextra -Werror -DARM9 -Itools/nds_stub -Isource -c source/main.c -o main_host.o
./preview checks        # 328 check ok
./preview fuzz 30000    # 랜덤 입력 30,000프레임 + 불변식 검증
./preview shots shots   # shots/*.ppm → python3 tools/ppm2png.py shots
```
- **경고 0개** (`-Wall -Wextra -Werror`, 모든 모듈 C99)

### 2) devkitARM 으로 `.nds` 만들기
```bash
export DEVKITPRO=/opt/devkitpro
export DEVKITARM=$DEVKITPRO/devkitARM
make -j$(nproc)         # → eunwoo-os-ds.nds
```

### 3) GitHub Actions 자동 빌드
저장소에 `.github/workflows/main.yml` 로 **`ci/build.yml`** 내용을 복사해 올리면
`main` 푸시마다 (1) gcc 호스트 체크 + fuzz (2) `devkitpro/devkitarm:latest` 도커 빌드 (3) `.nds` 아티팩트/릴리스가 자동으로 돌아갑니다.

### 4) DSi 에서 실행 (TWiLight Menu++)
1. `eunwoo-os-ds.nds` 를 SD카드 `sd:/roms/nds/` 에 복사
2. DSi 에서 TWiLight Menu++ 실행 → **EUNWOO-OS DS** 선택
3. 에뮬레이터(melonDS, DeSmuME, Lemuroid 등)는 파일을 열기만 하면 됩니다

## 🕹 따라 해 보기 (DSi에서 바로)
```sh
neofetch                         # 민트 ㅌ + 라이브 스펙
help                             # 내장 명령 60종
ls -la                           # 색상 + 모드 + nlink
cat /proc/cpuinfo                # ARM946E-S @ 67MHz
cat /proc/syscalls               # syscall 카운터
syscalls                         # 카운터 표
strace on                        # syscall 추적 켜기 → 명령 실행 → strace
ps                               # proc[] 테이블 (RUN/RDY/SLP)
top                             # 프로세스 스냅샷
sh demo_loop.sh                  # FizzBuzz (for/if/$((...))/파이프!)
cat hello.txt | grep -i hello | wc -l
for i in $(seq 1 5); do echo "$i x $i = $((i*i))"; done | sort -r
echo 440 > /dev/speaker          # 삐- 440Hz!
beep C5                          # 도-!
420                              # GOLD 모드 ON (한 번 더 치면 민트로)
trevor                           # 트래버 인사
df                               # ramfs/procfs/devfs/sd
```
`/home/eunwoo/.bashrc` 는 부팅 때 자동 실행됩니다 (`EUNWOO=king`, `EDITION='Mint Tieut'`, `alias ll='ls -la'`, `alias ..='cd ..'`, `alias cls='clear'`).

## 🧪 자동 테스트가 실제로 검증하는 것 (328 checks · 0 warnings)
- 부팅 시퀀스 10줄·스킵·~1.5초 타이밍·`/home/eunwoo/.bashrc` 자동 로드
- VFS: 존재성/권한/실행비트/링크수, 힙 할당·추가·해제, `ENOSPC`
- `/proc` 7파일 내용 (`cpuinfo` ARM946E-S, `meminfo` 4096 kB, `tasks` 표, `syscalls` 표, `inodes` 통계, `version` 정직 문구)
- `proc[]`: 5개 프로세스, pid/ppid, 상태 이름(RUN/RDY/SLP)
- 셸: 변수 `${}`/`$?`, `$((...))` 우선순위·나눗셈, `$( )`·백틱·중첩, 인용/이스케이프, `&& || ;`, 4단계 파이프·5단계 거부, `>` `>>` `<`, `if/elif/else`, `[ ]` 전 조건, `for`/`while`/`break`/`continue`, 함수 인자·재귀 가드, 별칭, `source`, `sh`/`bash -c`/`./demo_loop.sh`
- 파일 명령: `ls -l/-a/-la`, `mkdir -p`, `touch`, `cp`, `mv`, `rm`/`-rf`, `cat`, `echo -n/-e`, `printf`, `grep -i/-n/-v/-c`, `head/tail`, `wc`, `sort`, `uniq -c`, `seq`, `expr`, `calc`, `tr`, `cut`, `hexdump`/`xxd`
- 시스템 명령: `uname`, `whoami`, `hostname`, `date`, `uptime`, `free`, `df`, `ps`, `top`, `man`, `which`, `history`, `neofetch`, `trevor`
- syscall: 16종 카운터 증가, `syscalls`/`syscalls reset`, `strace on/off/clear`, 커널 파이프 쓰기→읽기
- 장치: `/dev/null`, `/dev/random`, `/dev/speaker`(440Hz/노트), `beep`, 부팅 차임, `420` 7음 징글 + 팔레트 변화 검증(픽셀 색 비교!)
- `/sd` 가짜 브리지: 미마운트 안내, `ls`/`cat`/`>`/`>>`/`touch`/`rm`/`mkdir` 라우팅, `df`
- UI: 히스토리 UP/DN(터치+물리), TAB 명령·경로·함수 완성·다중 후보 나열, CTRL+C, 백스페이스, 키 50개 전부 화면 내부·비겹침·히트테스트 중심 검증, SYM 31기호 전부 존재, SHIFT 대문자·기호 숫자열, 퀵바, **터치 키만으로 명령 타이핑→ENTER 실행**
- 물리 버튼: A/B/START/SELECT/X/Y/L/R/←→, 160줄 링 포화·스크롤 클램프
- `exit` 재로그인, `reboot` 소프트 리부트 후 ramfs 초기화
- 한계: 무한 루프 가드, 5단 파이프 거부, 0 나눗셈, 따옴표 미닫힘 복구, 함수 재정의·재귀 가드
- **fuzz 30,000프레임**: 랜덤 키·터치에도 콘솔 줄 수/스크롤/입력 길이/커서/키 수/레이어 불변식 유지 + 90회 전체 렌더 검증

## 📝 버전
- **v1.0.0** — 첫 공개: Fuzix/xv6-inspired 자작 커널 + `ewsh 1.0` + 터치 키보드 + 미리보기 + CI
