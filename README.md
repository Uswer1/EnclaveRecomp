# EnclaveRecomp

**Unofficial static-recompilation / Android port experiment for Enclave (2002) — WIP, not yet playable.**

> [!WARNING]
> **ПРОЕКТ НЕ ИГРАБЕЛЕН И НЕ ПРОХОДИМ. ЭТО НЕ РЕЛИЗ, А ЭКСПЕРИМЕНТ / ИССЛЕДОВАНИЕ.**
>
> Игра **запускается** на телефоне (TECNO LH7n, Android 12, Helio G99 / Mali-G57), показывает
> оригинальное меню с интро-роликами и звуком, запускает кампанию, но **пройти игру сейчас нельзя**.
> Честное состояние на 2026-12-18:
>
> - **Работает:** оригинальное (retail) меню движка — стрелки/д-пад двигают фокус, иконки-панорама
>   наведение; интро-ролики **со звуком**; кампания **Света** — первый уровень (`Iellon_Dungeon`)
>   можно пройти до конца, сохранение записывается; кампания **Тьма** — выбор Тьмы, ролик, катсцена
>   `csd01`, загрузка `Zuranas_Mansion` и геймплей в ней; **21:9** в уровне; **экранный геймпад**
>   (меню и геймплей); звук (AAudio 48 кГц, DirectSound→микшер, звук Bink-роликов); поверхности
>   `CompiledSurfaces.xsu` (539 шт.) загружаются, RGB-«бабочки»-заглушки устранены.
> - **Не работает / остаётся:**
>   - **карта кампании после уровня — чёрный экран / зависание**: после scoreboard и сохранения
>     движок открывает `Gui_Map_01`, главный поток встаёт в ожидание и рендер прекращается —
>     **продолжить кампанию нельзя**;
>   - **«Загрузка» / «Продолжить» (Load/Continue) в меню виснет** на устройстве — загрузить сейв
>     пока нельзя;
>   - **у многих объектов и персонажа чёрные/тёмные текстуры** (освещение мира; GL-фикс в дереве и
>     сборке 15:56, проверка на устройстве не завершена);
>   - **10–20 fps** в мире на тестовом телефоне (в среднем ~14 за прогон уровня), меню/ролики
>     быстрее; для игры нужно 25–30+ стабильно;
>   - меню: краш при наведении на Options/Exit исправлен в сборке 16:22 (`BINK_MAX_HANDLES 8→64`),
>     полный проход по пунктам меню на устройстве ещё не подтверждён;
>   - данные игры ставятся только вручную через adb; APK debug-подписан; других телефонов/версий
>     Android не проверяли; звук 3D-аттенюации и дрейф не вылизаны; загрузка Тьмы до
>     `Zuranas_Mansion` занимает ~74 с.
>
> **Не открывайте issues/PR с файлами игры, APK, сгенерированным кодом или ссылками на скачивание
> игры.** Купите игру.

> [!WARNING]
> **NOT PLAYABLE AND NOT COMPLETABLE YET. THIS IS NOT A RELEASE — IT IS AN EXPERIMENT / RESEARCH PROJECT.**
>
> The port **boots** on a phone (TECNO LH7n, Android 12, Helio G99 / Mali-G57), shows the engine's
> original menu with intro movies and sound, and starts a campaign, but **you cannot finish the game
> today**. Honest state as of 2026-12-18:
>
> - **Works:** original (retail) engine menu — arrow keys / d-pad move focus, hover icons/panorama;
>   intro movies **with sound**; **Light** campaign — the first level (`Iellon_Dungeon`) can be played
>   to the end and a save is written; **Dark** campaign — side select, `STD01_01`, the `csd01`
>   cutscene, loading `Zuranas_Mansion` and gameplay there; **21:9** in levels; on-screen **gamepad**
>   (menus and gameplay); audio (AAudio 48 kHz, DirectSound → mixer, Bink movie audio);
>   `CompiledSurfaces.xsu` (539 surfaces) loads and the RGB placeholder "butterflies" are gone.
> - **Broken / still open:**
>   - **campaign map after a level — black screen / hang**: after the scoreboard and save, the engine
>     opens `Gui_Map_01`, the main thread blocks waiting and rendering stops — **you cannot continue
>     the campaign**;
>   - **Load / Continue from the menu hangs** on the device — saves cannot be loaded yet;
>   - **the player character and many objects are black/dark** (world lighting; the GL fix is in the
>     tree and in the 15:56 build, device confirmation unfinished);
>   - **10–20 fps** in the world on the test phone (~14 fps average over a level run); menus/movies are
>     faster; a playable game needs 25–30+ fps;
>   - the menu hover crash (Options/Exit) is fixed in the 16:22 build (`BINK_MAX_HANDLES 8→64`); a
>     full device sweep of all menu items is still pending;
>   - game data install is manual adb only; the APK is debug-signed; no other phones or Android
>     versions have been tested; 3D audio attenuation and drift are not polished; loading Dark's
>     `Zuranas_Mansion` takes ~74 s.
>
> **Do not open issues/PRs containing game files, APKs, recompiled output, or links to where to get
> the game.** Buy the game.

> [!IMPORTANT]
> **This repository contains no game code or assets.** You need your own legally obtained copy of
> **Enclave** (2002, PC). Everything derived from the game — the executable's translated code
> (`out_gen/`, `out_host/`, `out_arm64/`), the APK, movies (`.bik` → `.bkv`) and data — is generated
> or read locally from your own copy and must never be committed, uploaded or shared here.
>
> **В репозитории нет кода и ресурсов игры.** Нужна своя легально приобретённая копия **Enclave**
> (2002, PC). Всё производное от игры (сгенерированный код, APK, ролики, данные) получается локально
> из вашей копии и не должно попадать в репозиторий.

---

## Русский

### Что это

Неофициальный **эксперимент**: статическая рекомпиляция x86-исполняемых модулей Enclave (2002,
Starbreeze) в C и запуск получившегося кода на Windows (host-стенд) и Android (arm64) через
собственный рантайм и шимы. Игра при этом **не эмулируется** (нет CPU/GPU-эмулятора): машинный код
игры один раз переводится в C, а Win32/DirectInput/DirectSound/Bink/OpenGL заменяются нашими
реализациями; OpenGL 1.1 fixed-function эмулируется поверх OpenGL ES 3.

Это исследование, а не продукт: цель — понять, насколько далеко можно зайти, и задокументировать
найденные грабли (x87, SEH, куча, Bink, GL-освещение и т.д.). Подробности — в
[ARCHITECTURE.md](ARCHITECTURE.md), [STATUS.md](STATUS.md), [docs/TECHNICAL_NOTES.md](docs/TECHNICAL_NOTES.md).
Публичный план — в [ROADMAP.md](ROADMAP.md).

### Состояние

Полный список «что работает / что сломано» — в [STATUS.md](STATUS.md). Кратко (2026-12-18):

**Работает (проверено на устройстве, если не указано иное):**

- запуск на телефоне: оригинальное меню движка, стрелки/д-пад в меню, hover-иконки/панорама;
- интро-ролики со звуком (Bink-аудио → гостевой микшер);
- кампания **Свет**: первый уровень `Iellon_Dungeon` загружается из оригинального flow, вступление
  доигрывает, персонажем можно управлять (WASD/мышь/ESC), уровень **проходится до конца**,
  сохранение пишется;
- кампания **Тьма**: выбор Тьмы → `STD01_01` → катсцена `csd01` → загрузка `Zuranas_Mansion` →
  брифинг → короткая катсцена → геймплей; управление работает;
- **21:9** в уровнях (клиент 1568×720 1:1 в surface 2352×1080; 3D шире по FOV, 2D/меню — 4:3 по
  центру); маркер `srec_wide_off` возвращает 16:9;
- экранный **геймпад**: стик/д-пад (WASD ↔ стрелки), зона обзора, кнопки ATK/JMP/Q/E/T/F/SPC/TAB/
  C/X/ESC/ENTER, пилюля PAD; меню — стрелки + ВВОД, геймплей — WASD/обзор/кнопки. Физическая
  клавиатура/мышь (через adb) тоже доходят до DirectInput;
- звук: AAudio 48 кГц стерео, DirectSound → dsbridge, исправлена фазировка кольцевых курсоров
  (устранён «шипящий» звук), Bink-аудио роликов идёт в микшер;
- поверхности: `CompiledSurfaces.xsu` читается (539 surfaces), `WMSURFACE`/`WALLMARK`/декали/эффекты
  на месте, RGB-заглушки `$$$DEFAULT$$$` ушли (фикс `glob_match("*.*")` в win32-шиме);
- host-стенд: мир ~47–60 fps (clean release); устройство: мир 10–20 fps (среднее ~14), меню 50–65 fps.

**Не работает / известно:**

- **карта кампании после уровня**: после scoreboard/сохранения движок грузит `campaign.xw`,
  открывает `Gui_Map_01.bik`, но главный поток встаёт в `MSystem` wait-helper (`0x1000620A`/`0x10006230`)
  на счётчиках `[this+0x3c]`/`[this+0x40]`; кадры перестают идти, экран чёрный — **продолжить
  кампанию нельзя** (fault/halt нет; на хосте `LoadGame → карта` работает);
- **Load / Continue в меню виснет** на устройстве (по словам пользователя); загрузка сейва не
  работает, хотя сам сейв `gamestate.xrg` пишется;
- **чёрный персонаж / чёрные объекты / тёмный мир**: GL-освещение (RndrGL использует `GL_LIGHT0..7`
  и `glMaterialfv`) не эмулировалось — флаги `light[i].enabled` не ставились, свет считался нулевым;
  фикс (8 источников, color material, шейдер) в дереве и сборке 15:56, host-трасса подтверждает
  тёплый свет; на устройстве на момент публикации ещё наблюдаются чёрные объекты/текстуры;
- **10–20 fps** на тестовом телефоне в мире — неиграбельно; меню/загрузка быстрее;
- hover-краш меню (`BINK_MAX_HANDLES 8` → открытие 9-го hover-ролика) исправлен в сборке 16:22;
  полный проход Options/Exit на устройстве не подтверждён;
- загрузка `Zuranas_Mansion` на устройстве ~74 с; первый уровень (Свет) — минуты;
- 3D-аттенюация звука не применяется, позиционирование упрощено; пауза/резюм и дрейф курсоров —
  известные риски;
- часть имён из `xsu` отсутствует в XTC → слои скрываются (возможны пропавшие эффекты/GUI-элементы
  в редких случаях);
- проверено только на одном телефоне (TECNO LH7n, Android 12, Helio G99 / Mali-G57 MC2);
- сборка host-стенда — Windows-only (clang/lld из NDK, Windows SDK); данные ставятся вручную через
  adb; APK debug-подписан; установщика/импорта данных нет.

### Как это устроено

Коротко: 9 PE-модулей игры → `port/srec/srec.py` (Capstone → CFG → C на каждый блок) → сгенерированные
C-файлы + таблица диспетчера → нативная сборка (x64 host или arm64 Android NDK) → рантайм
(`srec_core.c`: гостевые регистры/память, теневой стек возвратов, x87/SSE, SEH, PE-загрузчик, HLE)
→ шимы Win32/DirectInput/DirectSound/Bink/OpenGL→GLES3 → Android-обёртка (Java Activity, JNI, EGL).

Подробно, с адресами, модулями, HLE-точками и форматами — [ARCHITECTURE.md](ARCHITECTURE.md) и
[docs/TECHNICAL_NOTES.md](docs/TECHNICAL_NOTES.md). Исходники и их назначение — [port/README.md](port/README.md).

### Сборка и запуск

Вам понадобятся: **своя копия Enclave** (GOG-переиздание проверено; файлы `Enclave.exe`, `*.dll`,
`Sbz1/`), Windows 10/11 x64, Python 3.12+, пакет `capstone`, NDK r28c (clang/lld), Windows SDK,
для APK — JDK 17, Android SDK (platform 35, build-tools), CMake/Ninja; для транскодирования видео —
FFmpeg (только как офлайн-инструмент, не входит в поставку).

Пошаговая инструкция (host, Android, данные, `.bik` → `.bkv`, маркеры, ограничения) —
**[BUILD.md](BUILD.md)**. Кратко:

```bat
:: 1. положите файлы своей копии Enclave в корень репозитория (Enclave.exe, *.dll, Sbz1\)
:: 2. host-стенд (Windows)
python port\srec\build_fast.py
:: 3. APK (нужен toolchain; см. BUILD.md)
python port\apk\tools\build_apk.py
```

**Игра не входит в репозиторий и не распространяется здесь.** Никакие `.exe/.dll/.xtc/.bvr/.bik`,
сгенерированный код, APK и ключи не должны попадать в git (см. `.gitignore`).

### Лицензия

Наш собственный код — **MIT** ([LICENSE](LICENSE)). Это не релиз и не коммерческий продукт.
**GPL-3.0** как альтернатива для нашего кода тоже возможна (совместима со всеми зависимостями;
текст — в [LICENSE-GPL-3.0.txt](LICENSE-GPL-3.0.txt)); как переключиться — в [CREDITS.md](CREDITS.md)
и [PUBLISH_INSTRUCTIONS.md](PUBLISH_INSTRUCTIONS.md). Сторонние компоненты — под своими лицензиями,
см. [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

### Правовая информация

- **Enclave** и связанные названия — собственность их правообладателей (Starbreeze Studios и
  правопреемников). Проект **не связан** с ними, не одобрен и не спонсируется ими.
- В репозитории — только оригинальный код, факты о бинарниках (адреса загрузки модулей, границы
  функций, имена импортов, HLE-точки, описания форматов) и сторонний код под его лицензиями.
  **Нет** кода игры, рекомпилированного вывода, ресурсов, роликов, APK и ключей.
- **Не открывайте issues/PR с файлами игры, рекомпилированным выводом, APK или ссылками на
  скачивание.** Такое будет удалено.
- Пожалуйста, **купите игру**.

### Благодарности

См. [CREDITS.md](CREDITS.md). Сторонние библиотеки: `stb_vorbis`, `stb_image` (public domain / MIT);
Capstone (BSD-3-Clause, только при трансляции); FFmpeg (LGPL/GPL-сборка, только офлайн-
транскодирование, в поставку не входит); Android NDK/LLVM, JDK, Android SDK — инструменты сборки.
Формат публичного README вдохновлён проектом
[RaymanOriginsRecomp](https://github.com/XDanfr/RaymanOriginsRecomp).

---

## English

### What this is

An unofficial **research experiment**: statically recompile the x86 PE modules of *Enclave* (2002,
Starbreeze) into C, then run that code on a Windows host harness and on Android (arm64) through our
own runtime and compatibility shims. The game is **not emulated** (there is no CPU/GPU emulator): its
machine code is translated once into C, and Win32 / DirectInput / DirectSound / Bink / OpenGL are
replaced by our implementations; OpenGL 1.1 fixed-function is emulated on top of OpenGL ES 3.

This is research, not a product: the goal is to see how far the approach goes and document the
pitfalls found along the way (x87, SEH, heap, Bink, GL lighting, ...). See
[ARCHITECTURE.md](ARCHITECTURE.md), [STATUS.md](STATUS.md) and
[docs/TECHNICAL_NOTES.md](docs/TECHNICAL_NOTES.md). The public plan is in [ROADMAP.md](ROADMAP.md).

### Status

The full "what works / what is broken" list is in [STATUS.md](STATUS.md). In short (2026-12-18):

**Works (device-verified unless noted):**

- boots on a phone: the engine's original menu, arrows/d-pad navigation, hover icons/panorama;
- intro movies with sound (Bink audio → guest mixer);
- **Light** campaign: the first level `Iellon_Dungeon` loads through the retail flow, its intro cutscene
  completes, the player is controllable (WASD/mouse/ESC), the level can be **played to the end**, and
  a save is written;
- **Dark** campaign: select Dark → `STD01_01` → `csd01` cutscene → `Zuranas_Mansion` loads → briefing
  → short cutscene → gameplay, with working controls;
- **21:9** in levels (1568×720 client mapped 1:1 into the 2352×1080 surface; wider 3D FOV, 2D/menus
  stay 4:3-centred); the `srec_wide_off` marker restores 16:9;
- on-screen **gamepad**: stick/d-pad (WASD ↔ arrows), look zone, buttons ATK/JMP/Q/E/T/F/SPC/TAB/C/X/
  ESC/ENTER and a PAD hide pill; menus use arrows + Enter, gameplay uses WASD/look/buttons. Physical
  keyboard/mouse (via adb) also reaches DirectInput;
- audio: AAudio 48 kHz stereo, DirectSound → dsbridge, ring-cursor frame alignment fixed (the
  "hissing" audio), Bink movie audio fed into the mixer;
- surfaces: `CompiledSurfaces.xsu` loads (539 surfaces); `WMSURFACE`/`WALLMARK`/decals/effects render;
  RGB placeholder squares (`$$$DEFAULT$$$`) are gone (`glob_match("*.*")` fix in the win32 shim);
- host harness: ~47–60 fps world (clean release); device: 10–20 fps world (~14 average), 50–65 fps
  menus.

**Broken / known issues:**

- **campaign map after a level**: after the scoreboard/save the engine loads `campaign.xw` and opens
  `Gui_Map_01.bik`, but the main thread blocks in the `MSystem` wait helper (`0x1000620A`/`0x10006230`)
  on counters `[this+0x3c]`/`[this+0x40]`; frames stop and the screen is black — **the campaign
  cannot be continued** (no fault/halt; a host `LoadGame → map` run works);
- **Load / Continue from the menu hangs** on the device (user report); loading a save does not work,
  although the save itself (`gamestate.xrg`) is written;
- **black character / black objects / dark world**: RndrGL uses `GL_LIGHT0..7` and `glMaterialfv`, but
  the GLES compatibility layer never set `light[i].enabled` and supported only two lights, so the
  lighting term was zero. The fix (8 lights, color material, shader) is in the tree and in the 15:56
  build and is confirmed by a host trace; on the device, black objects/textures are still reported
  at the time of publication;
- **10–20 fps** in the world on the test phone — not playable; menus/loading are faster;
- the menu hover crash (`BINK_MAX_HANDLES 8` → opening a 9th hover movie) is fixed in the 16:22 build;
  a full device sweep of Options/Exit is still pending;
- loading `Zuranas_Mansion` on the device takes ~74 s; the first level (Light) takes minutes;
- 3D audio attenuation is not applied and positioning is simplified; pause/resume and cursor drift
  remain risk areas;
- some surface names loaded from `xsu` are absent from the XTC texture container and their layers are
  skipped (rare effects/GUI elements may be missing);
- tested on one phone only (TECNO LH7n, Android 12, Helio G99 / Mali-G57 MC2);
- the host build is Windows-only (NDK clang/lld, Windows SDK); game data is installed manually via
  adb; the APK is debug-signed; there is no installer or data import UI.

### How it works

Short version: nine PE modules → `port/srec/srec.py` (Capstone decode → CFG → C per basic block) →
generated C + dispatcher table → native build (x64 host or arm64 Android NDK) → runtime
(`srec_core.c`: guest registers/memory, return shadow stack, x87/SSE, SEH, PE loader, HLE) → shims for
Win32/DirectInput/DirectSound/Bink/OpenGL→GLES3 → Android wrapper (Java Activity, JNI, EGL).

Details — modules, load addresses, HLE points, formats — are in [ARCHITECTURE.md](ARCHITECTURE.md)
and [docs/TECHNICAL_NOTES.md](docs/TECHNICAL_NOTES.md); the source map is [port/README.md](port/README.md).

### Building and playing

You need **your own copy of Enclave** (GOG re-release tested: `Enclave.exe`, `*.dll`, `Sbz1/`),
Windows 10/11 x64, Python 3.12+ with `capstone`, NDK r28c (clang/lld), the Windows SDK; for the APK:
JDK 17, Android SDK (platform 35, build-tools), CMake/Ninja; for video transcoding, FFmpeg (an offline
tool only, not distributed here).

Step-by-step instructions (host, Android, game data, `.bik` → `.bkv`, markers, limitations) are in
**[BUILD.md](BUILD.md)**. In short:

```bat
:: 1. put the files of your own Enclave copy in the repo root (Enclave.exe, *.dll, Sbz1\)
:: 2. host harness (Windows)
python port\srec\build_fast.py
:: 3. APK (needs a toolchain; see BUILD.md)
python port\apk\tools\build_apk.py
```

**No game files are included or distributed here.** No `.exe/.dll/.xtc/.bik`, generated translation
output, APKs or keys may be committed (see `.gitignore`).

### License

Our own code is **MIT** ([LICENSE](LICENSE)). This is not a release and not a commercial product.
**GPL-3.0** is also a valid alternative for our code (compatible with all dependencies; text in
[LICENSE-GPL-3.0.txt](LICENSE-GPL-3.0.txt)); how to switch is described in [CREDITS.md](CREDITS.md)
and [PUBLISH_INSTRUCTIONS.md](PUBLISH_INSTRUCTIONS.md). Third-party components remain under their
own licenses — see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

### Legal

- **Enclave** and related names are trademarks/property of their respective rights holders
  (Starbreeze Studios and successors). This project is **not affiliated with, endorsed by or
  sponsored by** them.
- The repository contains only original code, configuration values and facts about the game's
  executables (module load addresses, function boundaries, import names, HLE hook points, data-format
  descriptions) and third-party code under its respective licenses. It contains **no** game code,
  recompiled output, assets, movies, APKs or keys.
- **Do not open issues or pull requests containing game files, recompiled output, APKs, or links to
  where to download the game.** Such content will be removed.
- Please support the official release: **buy the game**.

### Credits

See [CREDITS.md](CREDITS.md). Third-party code: `stb_vorbis`, `stb_image` (public domain / MIT);
Capstone (BSD-3-Clause, translation time only); FFmpeg (LGPL/GPL build, offline transcoding only, not
distributed); Android NDK/LLVM, JDK and Android SDK are build tools. The public README format was
inspired by [RaymanOriginsRecomp](https://github.com/XDanfr/RaymanOriginsRecomp).
