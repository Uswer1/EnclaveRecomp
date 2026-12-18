# Инструкция по публикации на GitHub (RU)

Пакет в этой папке — готовый к публикации репозиторий: только исходники порта, документация и
лицензии. **Ничего не отправлено (push) и никакие доступы не использовались.** Скрипт
`make_repo.py` помогает проверить пакет и создать локальный git-репозиторий; push выполняется
вами (или командой с `--push`, если у вас настроена авторизация git).

> **Главное:** проект — **WIP-эксперимент, не играбелен и не проходим**. Это явно написано в
> начале README (RU+EN) и в STATUS. Не называйте репозиторий/релиз «релизом» и не обещайте
> играбельность. Публикуйте только этот пакет; файлы игры, APK, `.bkv`, сгенерированный код,
> логи и тулчейн — **никогда**.

---

## 1. Что лежит в пакете

- `README.md` — двуязычный (RU + EN), с крупным блоком-предупреждением «не играбельно / не
  проходимо» в самом верху.
- `ARCHITECTURE.md`, `BUILD.md`, `STATUS.md`, `ROADMAP.md`, `docs/TECHNICAL_NOTES.md`.
- `CREDITS.md`, `THIRD_PARTY_NOTICES.md`, `NOTICE`, `LICENSE` (MIT), `LICENSE-GPL-3.0.txt`
  (альтернатива, по умолчанию не активна).
- `port/` — наш код: `srec` (транслятор + рантайм), `gles`, `win32`, `com`, `extthunk`, `seh`,
  `audio`, `video`, `android`, `apk` (Java/JNI/манифест/скрипты сборки), `formats`, `tools` +
  `port/README.md` (карта исходников). Только исходники: без `out_host/`, `out_arm64/`, `out_gen/`,
  `build/`, `out/*.apk`, `video/data/*.bkv`, `toolchain/`, `work/`.
- `scripts/` — обезличенные хелперы сборки/тестов (`host_*_test.py`, `device_world_test.py`,
  `package_apk_manual.py`, `run_native_manual.py`, `rebuild_native_one.py`).
- `.gitignore`, `.gitattributes`, `make_repo.py`, эта инструкция.
- **Скриншотов и `docs/media` нет** — по решению пользователя на этапе публикации. (Если позже
  захотите добавить — см. §11; по умолчанию не добавляйте.)

Чего в пакете **нет и не должно быть**: `Enclave.exe`, `*.dll` игры, `Sbz1/`, `*.xtc`, `*.xwc`,
`*.xrg`, `*.xmd`, `*.xw`, `*.xsu`, `*.xsa`, `*.xtx`, `*.bik`, `*.bkv`, `*.mpp`, `*.cab`, `*.cfg`
игры, сгенерированных `out_*`, `*.obj`, APK, `.so`, тулчейна, `work`-логов/дампов/бэкапов,
номеров телефонов/серийников, личных путей, ключей и паролей. `make_repo.py --check` проверяет это
автоматически (расширения, имена каталогов, размер, бинарность, шаблоны секретов/личных путей,
наличие обязательных файлов и предупреждений в README/STATUS).

## 2. Лицензия: MIT по умолчанию, GPL-3.0 — альтернатива

Сейчас активно **MIT** (`LICENSE`): короткая разрешительная лицензия; код можно использовать,
менять и распространять, в том числе в закрытых проектах, при сохранении копирайта и текста
лицензии. В README указано: «MIT для нашего собственного кода; GPL-3.0 — альтернатива».

**GPL-3.0** (текст уже лежит в `LICENSE-GPL-3.0.txt`) — копилефт: любой, кто распространяет
производную работу, обязан открыть её исходники под GPL-3.0. Она **не обязательна** здесь: в
отличие от образца RaymanOriginsRecomp (там GPL понаследству от Unleashed Recompiled), в нашем
дереве нет GPL-кода — только наш код (MIT) и `stb_vorbis`/`stb_image` (public domain / MIT),
Capstone (BSD, только инструмент) и FFmpeg (не распространяется). Обе лицензии совместимы со
всеми зависимостями; выбор — вопрос вашей позиции (разрешить или требовать share-alike).

**Как переключиться на GPL-3.0 (одним файлом + пара строк):**

1. Замените содержимое `LICENSE` текстом из `LICENSE-GPL-3.0.txt` (и удалите
   `LICENSE-GPL-3.0.txt`).
2. В `README.md` (оба языковых раздела, раздел License) и в `NOTICE`/`CREDITS.md`/`THIRD_PARTY_NOTICES.md`
   замените «MIT» на «GPL-3.0» (ссылка на `LICENSE` остаётся), строку про альтернативу уберите.
3. В `make_repo.py` проверка `LICENSE` ожидает `MIT License` — поменяйте её на проверку
   `GNU GENERAL PUBLIC LICENSE` (или удалите эту проверку).
4. Закоммитьте изменение до push.

Если сомневаетесь — оставляйте **MIT**: для исследовательского эксперимента и максимального
переиспользования она проще, а текст GPL-3.0 всегда можно активировать позже (но не наоборот —
если код уже разошёлся под MIT, отозвать его нельзя).

## 3. Имя, описание, топики

Рекомендуемое имя репозитория (выберите одно; GitHub позволяет переименовать позже):

- **`EnclaveRecomp`** — основной вариант (в стиле `RaymanOriginsRecomp`, ясно, что это рекомпиляция).
- `EnclavePort` — если акцент на Android-порт.
- `enclave-recomp` — если предпочитаете kebab-case.

**Description (About):**

> Unofficial static recompilation / Android port experiment of Enclave (2002) — WIP, not yet playable

(по-русски в About можно не дублировать; при желании: «Неофициальный эксперимент: статическая
рекомпиляция Enclave (2002) и Android-порт — WIP, не играбельно»).

**Topics** (About → шестерёнка → Topics; до 20, строчные, через дефис):

`enclave`, `starbreeze`, `static-recompilation`, `recompilation`, `x86`, `android`, `opengl-es`,
`reverse-engineering`, `game-port`, `experiment`, `wip`, `not-playable`

**Оформление:** README отображается автоматически из корня. Скриншотов/обложки нет (не добавляйте
без отдельного решения — см. §11). **Releases не создавайте** — это не релиз. Issues можно
включить (в README есть правила: без файлов игры/APK/ссылок на скачивание) или временно отключить
в Settings → Features. Wiki/Discussions не нужны.

## 4. Шаг 1. Финальная проверка пакета

Откройте терминал в папке `public_release` (`cd <путь>\public_release`) и выполните:

```bat
python make_repo.py --check
```

Ожидаемый результат: `RESULT: PASS`, 212 файлов, ~4,1–4,2 МБ, без бинарников и секретов.
(Точные цифры печатает сам скрипт.) Если он что-то нашёл — исправьте до продолжения.

При желании до push:
- впишите своё имя/ник в copyright-строку `LICENSE` (сейчас «Enclave recompilation experiment
  contributors») — не обязательно;
- проверьте `README.md` в предпросмотре (GitHub покажет его на странице репозитория);
- убедитесь, что вы **не** добавляли скриншоты и `docs/media`.

## 5. Шаг 2. Создайте пустой репозиторий на GitHub (через веб)

1. Войдите на <https://github.com> → **New repository** (или <https://github.com/new>).
2. **Repository name:** `EnclaveRecomp` (или выбранное имя).
3. **Description:** строка из §3.
4. **Public** (или Private на первый раз, если хотите сначала посмотреть; потом можно сделать
   публичным в Settings → General → Danger Zone → Change visibility).
5. **НЕ ставьте галочки** «Add a README file», «Add .gitignore», «Choose a license» — репозиторий
   должен быть пустым, иначе `git push` конфликтует с первым коммитом.
6. **Create repository**.

После создания GitHub покажет подсказки `…or push an existing repository from the command line` —
используйте шаг 3.

## 6. Шаг 3. Создайте локальный репозиторий и отправьте (push)

**Вариант А (скрипт, рекомендуется):**

```bat
cd <путь>\public_release
python make_repo.py --remote https://github.com/<USER>/EnclaveRecomp.git
git push -u origin main
```

Скрипт ещё раз проверит пакет, сделает `git init -b main`, `git add -A`, локальный коммит и
добавит remote `origin` (без push). Затем `git push -u origin main` отправит на GitHub.

**Вариант Б (вручную):**

```bat
cd <путь>\public_release
git init -b main
git add .
git status                 :: убедитесь, что в списке только наши файлы
git commit -m "Initial public release: Enclave static-recompilation experiment (WIP, not playable)"
git remote add origin https://github.com/<USER>/EnclaveRecomp.git
git push -u origin main
```

**Вариант В (`gh` CLI):** в среде подготовки `gh` не установлен; он не обязателен. Если позже
поставите (например, `winget install GitHub.cli`), можно так:

```bat
gh auth login
cd <путь>\public_release
python make_repo.py --check
gh repo create <USER>/EnclaveRecomp --public --source . --remote origin --push ^
  --description "Unofficial static recompilation/Android port experiment of Enclave (2002) — WIP, not yet playable"
```

**Авторизация push:** git спросит логин/пароль или откроет браузер (Git Credential Manager). Для
HTTPS вместо пароля — Personal Access Token (Fine-grained/classic с правом `Contents: Read and
write` для этого репозитория) или SSH-ключ (`git@github.com:<USER>/EnclaveRecomp.git`). Если
push отклонён (`Authentication failed` / `Support for password authentication was removed`) —
настройте credential manager/PAT/SSH и повторите. **Никому не пересылайте токены; не вставляйте
их в файлы или команды в истории.**

**Проверка после push:**

```bat
git status                 :: working tree clean
git log --oneline -3
git remote -v
git ls-files | find /c /v ""   :: число файлов (212)
```

## 7. Чек-лист перед push

Пройдите по пунктам (многие проверяет `make_repo.py --check`):

- [ ] `python make_repo.py --check` → `RESULT: PASS`.
- [ ] `git status` показывает только наши файлы (после `git add .`); нет `Enclave.exe`, `*.dll`,
      `Sbz1/`, `*.xtc`, `*.xwc`, `*.xrg`, `*.bik`, `*.bkv`, `*.mpp`, `*.cab`, `*.cfg`.
- [ ] Нет `port/srec/out_host/`, `out_arm64/`, `out_gen/`, `port/apk/out/`, `*.apk`, `port/toolchain/`,
      `port/work/`, `*.obj`, `*.so`, `*.keystore`, `*.jks`.
- [ ] Нет скриншотов, `docs/media`, картинок (`*.png`, `*.jpg`) — если вы не приняли отдельное
      решение их добавить (см. §11).
- [ ] Нет логов, дампов, `devshots`, личных данных (серийник телефона, локальные абсолютные
      пути вида «диск:\...\игры» или «диск:\Users\...», e-mail/имена, токены, пароли).
- [ ] Размер пакета ~4,1 МБ (212 файлов), самый большой файл < 1 МБ; ничего > 8 МБ.
- [ ] `README.md` начинается с предупреждения «не играбельно / not playable» (RU+EN) и содержит
      «no game code or assets» / «нет кода и ресурсов игры».
- [ ] В `STATUS.md` есть секция «Known issues — NOT yet playable / Известные проблемы».
- [ ] Лицензия выбрана: по умолчанию `LICENSE` = MIT; при переключении на GPL-3.0 — см. §2, и
      проверка в `make_repo.py` обновлена.
- [ ] В репозитории на GitHub: Description и Topics заполнены; **Releases не создан**; ветка по
      умолчанию `main`; репозиторий пустой перед push (без автосозданного README).
- [ ] Вы не прикладываете к issues/PR/Releases файлы игры, APK, `.bkv`, сгенерированный код или
      ссылки на скачивание игры.
- [ ] Понимаете, что проект публикуется как **WIP-эксперимент**, а не как рабочая игра.

## 8. После публикации

- Откройте страницу репозитория и проверьте отображение README (таблицы, предупреждения
  `> [!WARNING]`/`> [!IMPORTANT]` поддерживаются GitHub).
- Проверьте, что в файлах на GitHub нет лишнего (например, через вкладку Code или
  `git ls-files`), и что нет релизов/ассетов.
- Если GitHub/правообладатель попросит что-то убрать — не спорьте: удалите спорный материал
  (например, если позже добавите скриншоты/медиа), оставьте только код и документацию.
- При обновлениях: держите README/STATUS честными; не обещайте играбельность, пока P0 в
  `ROADMAP.md` не закрыты; не коммитьте игровые файлы/вывод.

## 9. Если что-то пошло не так

| симптом | что делать |
|---|---|
| `git commit` просит identity | `git config user.name "Ваше Имя"` и `git config user.email "you@example.com"` (или `--global`), затем `python make_repo.py` снова |
| `git push` → `Authentication failed` / `Support for password authentication was removed` | настройте Git Credential Manager, PAT (Contents: Read and write) или SSH-ключ; см. §6 |
| `git push` → `rejected ... fetch first` / `non-fast-forward` | вы создали репозиторий с README/лицензией. Либо создайте пустой репозиторий заново, либо `git pull --rebase origin main` (аккуратно объедините), затем push |
| `make_repo.py --check` ругается на секрет/путь | посмотрите файл и строку в выводе; уберите/обезличьте; проверка ищет типовые токены, приватные ключи, локальные пути и serial-подобные строки |
| случайно закоммитили игровой файл/APK | **до push**: `git rm --cached <файл>`, поправьте `.gitignore`, `git commit --amend`; **после push**: удалите из истории (`git filter-repo`/BFG) и запросите очистку у GitHub; не оставляйте в истории |
| GitHub показывает большие файлы / предупреждает о секретах | удалите их из индекса и истории; при необходимости пересоздайте репозиторий |
| `gh: command not found` | это нормально; `gh` не обязателен — используйте веб-вариант (§5–6) |

## 10. Проверка «а что реально уйдёт в git»

```bat
cd <путь>\public_release
git ls-files
```

В списке должны быть только: `.gitattributes`, `.gitignore`, `ARCHITECTURE.md`, `BUILD.md`,
`CREDITS.md`, `LICENSE`, `LICENSE-GPL-3.0.txt`, `NOTICE`, `PUBLISH_INSTRUCTIONS.md`, `README.md`,
`ROADMAP.md`, `STATUS.md`, `THIRD_PARTY_NOTICES.md`, `docs/TECHNICAL_NOTES.md`, `make_repo.py`,
`port/**` (исходники/README), `scripts/**`. Ничего из игры, сборки, тулчейна, логов, картинок.

## 11. Если позже захотите скриншоты

Сейчас их **намеренно нет** (решение пользователя). Если позже решите добавить 2–4 своих
скриншота (широкий 21:9 мир, меню, Тьма) — как в образце RaymanOriginsRecomp:

- только **ваши** снимки с вашего устройства, без чужих сессий и личных данных в кадре;
- положите в `docs/media/` (например, `world-21x9.png`, `menu.png`, `dark-zuranas.png`),
  добавьте ссылки в README (RU и EN) и подпись, что это кадры игры и их можно убрать;
- помните: это изображения контента игры (как в других рекомпиляциях); если не хотите
  юридических вопросов — не добавляйте; `make_repo.py --check` сейчас **специально** считает
  картинки ошибкой — при добавлении обновите проверку (или добавьте явный флаг);
- после добавления — снова `python make_repo.py --check`, коммит и push.

## 12. Что было сделано агентом (и чего нет)

- Пакет собран из исходников порта; личные пути/серийники/абсолютные пути автора вычищены;
  скрипты сборки/тестов вынесены в `scripts/` и сделаны относительными; Build/README/STATUS/
  ROADMAP/лицензии/notice написаны; `make_repo.py` проверяет пакет; эта инструкция написана.
- **Не выполнено намеренно:** `git init`, коммит, создание репозитория на GitHub, push
  (нет доступов/креденшелов; `gh` не установлен). Всё это — ваши шаги из §5–6.
- В рабочем каталоге разработки остались оригинальные игровые файлы, сгенерированный код, APK и
  логи — они **не** входят в `public_release/` и не должны туда копироваться.

Удачи с публикацией! Если что-то в пакете нужно поправить (имя, лицензия, формулировки) — это
обычные текстовые файлы, правьте и снова `python make_repo.py --check`.
