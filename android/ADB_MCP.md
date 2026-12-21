# Android AI Live / ADB bridge (opt-in sideload builds)

[Импорт GLB, разделение, текстуры и анимация](ASSET_WORKFLOW.md)

[Запись проекта и экспорт MP4 в галерею](PROJECT_FILM.md)

[План работ, критерии проверки и пример для Android MCP Agent](AI_SCULPT_PLAN.md)

The Android MCP controlling the phone can use SculptForge's own named tools, not just tap coordinates. The bridge is a local ContentProvider transport to the existing AI Live Unix-domain socket. It uses Android's shell UID and DUMP permission; no TCP port, root, storage permission, background network service, or general-purpose Android code execution is added. The component is disabled in normal builds and cannot be enabled by the store build script. In the explicit Android bridge build AI Live defaults to on. The existing file, script, network and studio-policy checks remain in effect. The local fork is a separate non-membership build; it never claims an entitlement to upstream paid services.

## Build

From an Android SDK/NDK build environment:

```sh
scripts/android-build.sh --local-fork --adb-bridge --abi arm64-v8a
```

This is the independently built GPL local edition, with the upstream member sign-in, store billing/gate, membership prompts and upstream update check disabled at build time. No member token is created or faked, and upstream server access is unchanged. The normal release, members, Play and store build options remain unchanged. The authorized local bridge does not prompt for a pairing code. CI builds this local edition unsigned, then signs it using a dedicated deterministic public test key (signing/generate-local-public-test-key.py). The pinned SHA-256 certificate is `767a20a1ea01fd681003d3e6a6116bbc7be0a7c624b2c99a1f263ab57c3bce44`. This key is distinct from Android MCP Agent's key; anyone can reproduce it, so it is only for trusted development builds and is not a secure production signing identity. Verify the APK's source and SHA-256 before installing. Never grant signature-based trust solely on the basis of this certificate. A private production signing key should be used for distribution. The earlier random debug-key APK requires a one-time reinstall if its signature differs; export/backup projects before uninstalling. Future builds signed with this same certificate and matching package ID support in-place updates. Other build flavors' signing is unchanged.

## Phone MCP transport

The explicit Android ADB build starts a local listener regardless of legacy liveControl settings. Editor and AI view switch layouts without disabling access. Use Android ADB authorization or stop the MCP agent to manage access from that client. The following commands run **inside** the authorized Android shell; they do not require a computer or switching apps.

```sh
URI=content://org.sculptforge.app.adbbridge
content call --uri "$URI" --method open
```

Send a single compact JSON message (no trailing newline), encoded with base64. This keeps shell quoting and Unicode safe:

```sh
send() {
  content call --uri "$URI" --method send --arg "$(printf '%s' "$1" | base64 | tr -d '\r\n')"
}
send '{"hello":"sculptforge-live","v":1,"client":"Android MCP"}'
content read --uri "$URI/reply"
```

Confirm `paired:true` in the local bridge response. Do not read or store a resume secret in public logs. A paired client sends ordinary MCP tool messages:

```sh
send '{"jsonrpc":"2.0","id":1,"method":"tools/list"}'
content read --uri "$URI/reply"
send '{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"scene_overview","arguments":{}}}'
content read --uri "$URI/reply"
```

For a PNG result, send a viewport tool and then read **one** image reply using the dedicated binary endpoint:

```sh
send '{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"viewport_image","arguments":{"size":512}}}'
content read --uri "$URI/image" > /data/local/tmp/sf-view.png
```

The PNG can be returned by the phone MCP's file reader (for example adb_pull if under its size limit); remove temporary previews after use. For an image plus its metadata, read `/reply` instead, then parse the MCP content array. Do not call both endpoints for the same response.

- Send one request, wait for its response, and check `result.isError` and request id before the next edit. `queued` is not an execution result.
- `/reply` returns a complete JSON line, up to 64 MiB. `/image` extracts the first PNG from a reply up to 12 MiB. Each complete-line read has a 65-second deadline; a partial or timed-out line closes the socket. For long jobs, use `content call --method poll` on the same URI instead: it returns `waiting` or a base64 chunk of at most 6144 bytes; concatenate decoded bytes until a newline. Do not mix chunk polling with a complete-line read midway through a reply.
- The bridge accepts up to 64 KiB per request and one queued write. The phone MCP may have a smaller shell command argument limit. Split long sculpt strokes into intentional separate requests or use a staged input file; don't automatically repeat a mutation after a timeout.
- `content call --uri "$URI" --method close` closes the transport. The listener remains available to authorized local clients.
- `scripts/sf-adb-live.sh` is a convenience wrapper for these commands. It runs on Android under shell, not as the app or root.

## Reference-guided native sculpting

Stage a generated PNG from the phone into the private app cache (not an arbitrary destination):

```sh
content write --uri "$URI/input/lion-front.png" < /data/local/tmp/lion-front.png
content call --uri "$URI" --method image_path --arg lion-front.png
```

Wait for status=ready. The returned detail is the exact local path. Use it as `reference_add.path` (normal file approval still applies), with mode=scene, plane=front, a fixed scene_height and origin. Use an aligned profile PNG with plane=side and the same physical height. Embed the references in the project before clearing the staging inbox. `clear_images` clears only the bridge's staged images. Uploads are limited to eight images, 32 MiB each. Never use the staging transport for executable scripts.

For a sculpt from an AI-generated concept, first construct major volumes using native Move, Clay and Inflate; add the eyelids, nostrils, mouth and fur as actual geometry using sculpt layers and further brush strokes. Do not use a flat textured relief as a substitute. `reference_list` reports calibration; `reference_compare` returns reference / untextured geometry / silhouette error. After reading /image, call `content call --uri "$URI" --method last_image_info` to get numerical comparison results. The metric is overlap within the frame, not anatomical similarity. Keep the frame fixed and inspect additional views; never claim a 1:1 result based on IoU alone.

`stroke_reference` uses fixed original-image coordinates (0..1, top left), `index` selects the plane, and radius is a fraction of the plane's calibrated height. `dry_run:true` checks the supplied points without changing geometry; this does not guarantee every interpolated dab hits. `strict:false` allows an anchored Move stroke to extend beyond the silhouette. Native pressure ramp, taper, alpha rotation, surface distance, visible-only and contact-facing options are available; each actual stroke is undoable. Prefer short feature-specific paths and compare after each group.

## Agent modeling workflow

Blender-style iteration works by calling geometry operations, reading measurements and reviewing images rather than tapping UI buttons. Discover names and required parameters through tools/list; the active build's registry is authoritative. The following commands already exist unless noted:

1. Block out major forms (`blockout`, `scene_overview`, `measure`); inspect from several angles with `view_turntable` and `viewport_image`. Keep parts named and separate until the silhouette is right.
2. Sculpt secondary forms with scene-space `stroke`, detail presets, or viewport-space `stroke_screen`. The latter now validates coordinates, bounds sample count and supports `strict:true` to reject a path that misses the surface without sculpting across the gap. Use short strokes, compare views, then refine.
3. Add surface detail only after suitable topology/subdivision. Preserve useful paint, sculpt layers and undo; don't remesh indiscriminately.
4. Prepare non-overlapping UVs (`uv_auto`, `uv_unwrap`, `uv_pack`, `uv_info`). Use the new `texture_reference_image` to render the active Part with transparent background and an exact shared orthographic frame (clay, silhouette or view-space normal colors). Generate or paint a matching reference externally without changing view, framing or aspect, then use the new `texture_project` command. It bakes Base Color into a separate editable layer; it does not displace geometry.
5. Example: `{"name":"texture_project","arguments":{"path":"<chosen file>","view":"front","size":"1k","layer":"Face","feather":0.2}}`. The reference must match the active Part's local-space orthographic bounds: +Z front, -Z back, +X right, -X left, +Y top, -Y bottom. Fit the whole part with the original aspect ratio; `margin` adjusts padding. Use a transparent reference where possible. For the next view make another layer, then adjust opacity/blending. Hidden faces, sculpt masks, backfaces and self-occlusion are respected; occlusion by other Parts, arbitrary projection cameras and overlapping UV charts are not handled. On Android start with 1K; 2K is the projection cap. Image inputs are capped at 4096x4096 and 64 MiB compressed.
6. Use existing material/texture commands for roughness, metallic, normal, height, AO, etc. Check the result under PBR shading (`viewport_shading`) and from several angles. `texture_project` currently transfers Base Color/coverage only, not generated PBR channel maps.
7. Optimize/decimate with a specific triangle budget, inspect UVs/texture density, save a native project, export GLB, and inspect after reopening. The Android build lacks some desktop Python, third-party process and network-generation capabilities; the bridge does not pretend to implement Blender's bpy or external asset services.

## Validation checklist

- A normal APK has the provider disabled; an explicit bridge APK enables it. Verify that the shell has DUMP and a normal unprivileged app cannot open it.
- Opening while AI Live is disabled fails. A connected but unpaired client cannot list or mutate tools. After a successful authorized hello, list tools, read scene_overview, capture a PNG, run a short undoable edit, undo, disconnect, and verify another command is refused.
- Verify Android app lifecycle and screen rotation with active pairing; verify a failed or interrupted reply never triggers automatic replay.
- The native regression cases in tests/test_texture.cpp exercise orientation, source transparency, undo/redo, self-occlusion and masks. Run the project's `sculptforge_tests texture_project_reference` on a configured build.
- No Android SDK/device test is implied merely by adding these sources; the APK and device smoke test must pass before use.

## Local presentation mode

Explicit ADB-bridge builds also compile the local-only listener independently of HTTP. Online AI features remain unavailable; policy restrictions, SF_AI=off and --no-ai remain effective. When an authorized local client connects, the app presents the model without editor chrome, reference overlays, floor grid, mask tint, wireframe, group colors or split panes. The original settings and reference images are not edited. The footer provides Editor (keeps the listener and session active) and the actual tool activity, waiting, or failure status. Each accepted operation is queued for a frame before execution and its result is displayed before the next queued operation. Long synchronous native operations may still block frame rendering; this is not a video recorder or a promise of continuous progress. Confirmation dialogs remain available.

## Local sculpting loop

The explicit Android ADB live build uses the enabled local-control switch and the shell-only provider as authorization; it does not show a second pairing prompt. New model saves and exports are scoped to Projects/AI, staged references are read-only, and existing files are not overwritten by this unattended workflow. Unsaved scenes are backed up before replacement; operations that would otherwise prompt outside this scope return an error. Desktop pairing is unchanged.

The provider's blocking socket reader buffers replies independently of the ADB command. The optional exchange method submits a request and waits up to 1.5 seconds for the first reply chunk; waiting means the original request is still pending, never resend it blindly. Use poll or /reply to retrieve the result. stroke_sequence takes up to 16 native stroke argument objects and returns the per-stroke result/timing plus a final viewport image. Strokes are individually undoable and are presented in separate frames. reference_compare now compares visible mesh Parts by default (all=false for the active Part); it measures the silhouette, not anatomical similarity. No image-to-3D generator is involved.

## Direct Android MCP Agent integration (sculptProtocol 1)

The authorized local socket returns paired=true on hello when local authorization is active. Never log resume data. Only one send or exchange may be outstanding. Check status.pending before submitting. A Binder caller may set extras.bulk=true and a unique extras.requestKey on exchange. Pass the same key for poll. recover with that key restarts reading a partially consumed response from byte zero, without executing the request again. Ordinary shell poll remains 6144 bytes. The same shell UID, DUMP and AI Live restrictions apply.

Use sculpt_context to get active_id and part_select with part_id. An optional positive uint32 expected_part_id belongs alongside name and arguments in tools/call params. The live window rejects an active Part mismatch before executing the command. IDs are document-local. viewport_multiview returns 1–3 PNG blocks in the named order. surface_pick uses the calibrated reference convention of stroke_reference. See the linked plan for limits and acceptance tests.

## Switching apps during an Android MCP session

Start SculptForge and verify sculpt_status first. Switch to another app with Home, keeping the activity alive. With Android MCP 0.8.5 or newer and an explicitly started Full ADB local shell, the native sculpt tools can continue after screen-off. The MCP foreground service binds SculptSessionService while using the project. This service has no command or file interface. STOP releases the binding. Provider status reports sessionBound and interactive. Wake locks do not guarantee connectivity during Doze. After any interrupted operation, inspect sculpt_status and sculpt_review before deciding what to do. Never retry a pending edit automatically. Check that sculpt_status now returns background=true. Use sculpt_review for scene images. It renders the project offscreen without capturing the foreground app. The SDL event loop continues only in the explicit Android bridge build. An idle session does not redraw the scene. Android may reclaim or suspend the process. If the GPU cannot bind the offscreen context the connection closes. Return to SculptForge, check the outstanding reply and scene before sending new changes.

Device check on a disposable project: compare the active ID and undo revision before and after Home. Apply one stroke using expected_part_id, check the new revision and two views, then switch back. Verify that exactly one undo restores the original shape. Repeat a Home/resume cycle during a multi-stroke sequence and check the clean recording. Verify that no command is replayed after a lost connection.

## Проверка формы через Android MCP Agent 0.7

Начните с `sculpt_status`, для короткого ответа добавьте `compact=true`.
В `sculpt_batch` передавайте `expected_version` из `review.version` и для целевых шагов
`expected_part_id` из `active_id`. В прямом JSON-RPC оба поля идут в `params`
рядом с `name` и `arguments`. Версию следующего шага берите из успешного
`result.structuredContent.version`. После смены документа, геометрии, слоя,
ориентации референса или активной части прочитайте состояние ещё раз.

1. Для строгой проверки начните отдельным шагом `sculpt_stage` с `strict=true`,
   `goal`, `note` и `stage=1`. Режим сохраняется в проекте. Он контролирует
   объявленный этап и не заменяет визуальное решение художника.
2. Запросите `sculpt_review` с `neutral=true`, `sheet=true` и тремя группами
   `views` по очереди — `front left right`, `three_quarter top bottom`, `back`.
   Без sheet получите отдельные PNG. Для локальной проверки используйте
   center и radius. Увеличенный фрагмент не засчитывается в общий осмотр.
3. Для точной привязки выполните один шаг `frame_pick` с `frame_id`, `u`, `v`,
   `radius`, при необходимости `mirror=true`. Координаты 0…1 идут от левого
   верхнего угла **плитки**. Кольцо показывает проекцию радиуса. Отражение
   относится к мировой плоскости X=0. Получить pick_id можно только при
   попадании в видимую активную часть. При blocked измените видимость и
   повторите осмотр. Новый выбор заменяет предыдущий.
4. Отдельно откройте `sculpt_trial` с action=begin, сохраните trial_id.
   Android MCP Agent предварительно сохраняет checkpoint. Для пробы
   разрешена одна команда stroke, transform или sculpt_move. Пример шага
   после подстановки текущих идентификаторов

   ```json
   {"tool":"sculpt_move","expected_part_id":7,"args":{"pick_id":"from-frame-pick","delta":"0.01,0,0","radius":0.08,"depth":0.04}}
   ```

   Смещение задано в локальных координатах. Сравните результат через
   capture=compare с одним направлением. Запросите общий осмотр заново.
   Закончите через action=accept или reject с trial_id. Откат проверяет
   историю и контрольную сумму сцены. При конфликте используйте abandon
   только для освобождения пробы без изменения текущей геометрии.
5. Для продвижения на один этап отдельным шагом передайте `sculpt_stage`
   с номером этапа, note, verified=true, receipt, worst и next_edit.
   Сверьте missing и missing_on_client. При обрыве связи обновите статус.
   При отказе просмотра после успешной правки повторите только просмотр.

### Инструменты

- `sculpt_card` хранит роль и parent_id. Для первичных частей используйте
  head, jaw, skull. `sculpt_landmark` хранит источник, точку на плоскости,
  сторону, уверенность и калибровку. При needs_review проверьте метку заново.
- `sculpt_loft` строит замкнутый объём по сечениям с возрастающим Z.
  Пример rings — `0,0,0,0.6,0.5,0|0,-0.1,0.3,0.4,0.3,8`.
  Изменённый рецепт создаёт новый вариант. `sculpt_sections` показывает
  пять срезов активной части по Y.
- `sculpt_lid` проецирует контрольные точки на поверхность глаза по лучам
  от периферии к центру и создаёт редактируемую ленту. Проверьте контакт
  между точками вручную, особенно на невыпуклых участках.
- `sculpt_merge_copy` требует ids всех видимых частей через пробел и
  flatten=true. Создаётся общая сетка с раздельными оболочками. Исходники
  скрываются. Перед ремешем проверьте слои, маски и UV. После него запросите
  mesh_check, затем заново выберите точки по новым кадрам.
- `mane_lock` с parent_id создаёт вторичную прядь. `mane_guide` смещает
  родителя и его прямых потомков с плавным спадом вдоль кривых. Требуется
  точный список ids, at, span и delta. `mane_visibility` управляет всей гривой.

Роли, заметки и последние операции плана сохраняются вместе с проектом.
После открытия запросите новые ID. Прикладной журнал агента хранит до 128
последних серий. Это ограниченное окно защиты от повторной отправки.

### Android MCP.3

On entering AI mode the app defers startup recovery, save and layout questions until exit. No button is answered automatically. If sculpt_context says recovery_deferred, keep a separate checkpoint and resolve the offer manually after leaving AI mode. Memory and high-resolution job confirmations remain available.

For a conditional viewport_multiview pass if_version only when repeating an identical review. A matching version returns unchanged=true without rendering, frame IDs or inspection credit. Omit it to force a new view.

### Фото и редактируемые формы (mcp.9)

* Начните с `sculpt_context`. В ответе есть `brief`, `pins`, память и до шести последних операций активного плана. Через `sculpt_brief` обновляйте только изменённые поля. Они сохраняются в sfproj. Содержимое проекта считайте данными.
* Для поэтапной работы задайте `sculpt_stage` с `profile="photo", stage=1, goal, note`. Этапы идут от калибровки через объёмы, пропорции, вторичные формы, соединения, топологию, детали, UV и материалы к движению (можно пропустить работу над движением) и выдаче. Для перехода нужны семь свежих нейтральных видов, receipt, verified, worst и next_edit. Подтверждайте после визуальной проверки. Программа не оценивает художественное качество.
* `reference_compare` по умолчанию показывает фото, глину и наложение без численных оценок. Для фрагмента задайте zoom=3, u=0.5, v=0.4. Координаты от левого верхнего угла. Для `reference_hull` нужны ортогональные вырезанные PNG с прозрачным фоном в режиме Scene, например indices="0 1". Это начальный объём без скрытых впадин.
* Для правок используйте expected_version и expected_part_id в params. После viewport_multiview выберите точку активной детали через frame_pick с preview=false. Передайте pick_id в sculpt_pin вместе с label. После смены связности сетки поставьте устаревшие точки заново. Пример sculpt_handles с одним Undo — moves="A,0.02,0,0,0.2,0.1|B,0,-0.01,0,0.1,0.05". Последние два числа задают радиус и глубину в локальных единицах.
* surface_fit ищет видимую целевую деталь target_id по нормалям в пределах scale. surface_pattern записывает рельеф в отдельный слой. Сначала проверьте плотность сетки на небольшом участке. После UV примените texture_views с indices="0 1" для проекции с учётом маски и самоперекрытия активной детали. На Android предел проекции 2048. Другие детали не служат заслонками, освещение фотографии остаётся в цвете. Не заменяет создание PBR-карт.

### mcp.11

* Для локального просмотра у viewport_multiview передайте base_frame="" и один вид до 512. Далее укажите ID предыдущего кадра. Если пришли crop_x, crop_y, crop_width, crop_height, вставьте PNG в указанный прямоугольник. Координаты frame_pick считаются по исходному квадрату size. При потере базы запросите весь кадр. После такого просмотра этап не засчитывается. adaptive=true разрешает уменьшать размер при дефиците памяти.
* reference_compare с markers=true рисует независимые свежие ориентиры на фото и наложении. surface_contact проверяет до 4096 незащищённых вершин относительно выпуклой опоры target_id. tolerance в мировых единицах. Это радиальная выборка для последующего визуального осмотра. Полная проверка пересечений требует отдельной работы.
* sculpt_card хранит defect, protect и depth_limit. В строгом режиме проверяются перечисленные в PanelAiLink операции изменения топологии и глубина sculpt_handles и sculpt_move. Для проверки рисков откройте parts[].topology_risks. Защита карточки не блокирует ручную работу пользователя. В sculpt_lid параметр opening смещает внутренние направляющие по Y с закреплёнными концами.
* Одна проба sculpt_trial также допускает sculpt_handles, surface_fit или surface_pattern. Смотрите suggested в sculpt_context. После отклонения повторно получите версию.
* Локальные texture_project и texture_views используют отдельный снимок на рабочем потоке и сверяют версию перед публикацией. Для нового слоя доступно до 4096 при достаточном запасе памяти. Действующая текстура сохраняет свой размер. При тайм-ауте сначала проверьте состояние и журнал.

### mcp.12

* reference_add и reference_set поддерживают yaw, pitch в градусах относительно плоскости и camera_distance в мировых единицах от origin. Ноль даёт ортографию. Для перспективы ставьте origin на объект, scene_height задаёт высоту поля в этой плоскости. Углы и расстояние задаёт агент по референсам. reference_hull требует ортогональных исходников.
* Один reference_compare с indices="0 1 2", focus=1, zoom=3, u=0.5, v=0.4, size=256 выдаёт общий лист фото, нейтральной формы, наложения и увеличенной второй строки. Для визуальной проверки силуэта используйте silhouette=true. Сопоставление без оценки сходства.
* texture_views с balance=true согласует экспозицию с первым фото в ограниченном диапазоне. 2K и 4K обходятся плитками. Полный выходной слой остаётся в памяти. Отблески и направленные тени надо проверять визуально.
* sculpt_branch создаёт рабочую копию с сохранением трансформации и скрывает источник. workspace_trim освобождает деревья пересечений скрытых неактивных частей, запрашивает у Linux выгрузку страниц их крупных массивов и возвращает объём запроса. ОС решает, сколько памяти освободить.
* После полного обзора changed_since_review показывает изменения частей текущей сессии. last_review хранит предыдущий переход в проекте. Он не даёт зачёта в новой сессии. В режиме photo перед детализацией и выдачей проверяются дублированные и вырожденные грани видимых частей.

### mcp.13

* При повторе viewport_multiview с теми же настройками передайте if_version и wait_ms от 1 до 5000. Для локальной сессии один запрос ждёт смены версии или таймаута. Поток интерфейса свободен. При таймауте возвращается unchanged без изображения. Если клиент отключился, сначала проверьте outstanding.
* У texture_views есть необязательная сила локального выравнивания света delight от 0 до 1. Начните с 0.4. Слишком большое значение может ослабить естественный градиент цвета самого объекта. balance отдельно согласует среднюю экспозицию фотографий.
* В фоновом режиме при обработке запросов или при нехватке доступной памяти приложение автоматически освобождает скрытые неактивные BVH и запрашивает выгрузку страниц крупных буферов. Видимые экземпляры защищают общие данные. Android определяет итоговый объём выгрузки.

### mcp.14

В фоне поступление сообщения пробуждает основной поток напрямую через condition_variable. Ожидание системных событий ограничено 150 мс. При активной работе сохраняется прежний темп.

### mcp.15

При холодном запуске с заблокированным экраном на Android 14+ сборка с мостом сохраняет поверхность SDL до отсоединения окна или первого фокуса после разблокировки. Политика блокировки экрана остаётся системной. Android может отложить запуск самой Activity.

### mcp.16

На Android 14+ при заблокированном холодном старте сборки с мостом SDL может вообще не получить surfaceCreated. В этом случае для инициализации EGL используется собственная поверхность приложения с очередью из трёх буферов. Она освобождается при появлении штатной поверхности или завершении Activity. Изображение экрана Android не захватывается. Приложение не снимает блокировку. При запрете запуска Activity системой холодный старт остаётся отложенным.

### mcp.17

Связь рабочей копии с исходником при сохранении использует индекс в файле. После открытия source_id указывает на текущий ID исходника. Для старых проектов без сохранённого индекса и при отсутствии исходника возвращается 0. Уточните исходник визуально. В фоне команды обрабатываются между опросами событий SDL.

### mcp.18

* view_turntable с passes=true, yaw=30, elevation=10 и size=384 даёт одну полосу с одинаковой камерой. Слева текущий материал, в центре нейтральная форма, справа рёбра активной детали на форме. Отчёт не подтверждает прохождение этапа.
* mesh_check с quality=true дополнительно проверяет экспортируемые грани активной детали. Указаны количество четырёхугольников и отдельных треугольников, грани с отношением длин сторон более 4, с углами вне 30–150 градусов и с риском перегиба. На чистой закрытой четырёхугольной сетке указано число вершин, где сходится не четыре грани. Эти признаки помогают выбрать участки для осмотра. Они не являются оценкой сходства с фотографией. Перед qremesh создайте sculpt_branch, после проверьте качество, UV и слои.
* Идеи для независимой реализации взяты из описания проверочных ракурсов https://github.com/0xCodez/astra-3d-studio и анализа качества ретопологии https://github.com/codepawl/anvil. Внешние движки и исходный код этих проектов в APK не включены.

### mcp.20

Локальные qremesh, remesh и decimate требуют отдельную рабочую копию, созданную через sculpt_branch, актуальные expected_version и expected_part_id. При расхождении координат, треугольников, пар четырёхугольников, UV, цветов, маски, слоёв или трансформации создайте новую ветвь. part_delete не удаляет связанный исходник. При необходимости полностью сохранить детали оставьте исходную сетку в проекте и используйте её для рендера. Перестроенная сетка может утратить детали. Без разрешения на такую потерю ограничьтесь mesh_check с quality=true и визуальным просмотром passes=true.

### mcp.22

Кнопка Editor оставляет доступ и сессию. AI view возвращает вид без интерфейса. Отключение доступа остаётся в настройках. Локальный сокет хранится в приватном каталоге files и при исчезновении пути восстанавливается слушателем. При разрыве сначала запросите status. Не повторяйте изменения без проверки.

Для сборки arm64 с мостом нужен rustc и rustup target add aarch64-linux-android. В неё включены два CPU-ядра Anvil (CodePawl, AGPL-3.0-only, third_party/anvil/NOTICE). Полный исходный код сборки и инструкции доступны по адресу https://github.com/Sheidy007/SculptForge/tree/ai-sculpt-session .

1. Сделайте sculpt_branch и запомните source_id. Оставьте исходник скрытым.
2. На копии выполните qremesh, проверьте mesh_check с quality=true. Для мелких форм подберите достаточную плотность. Слишком редкая сетка не передаст мелкий рельеф.
3. Вызовите reshape с tool=surface_fit. Аргументы engine="anvil", target_id=source_id, scale — ограничение смещения в локальных единицах, amount от 0 до 1. normal_dot=0.65 ограничивает угол нормалей, fair=true включает предварительную двустороннюю фильтрацию четырёхугольников. По умолчанию она выключена. Сначала используйте малый радиус действия. Маски, center и radius ограничивают регион.
4. Проверьте новый слой Anvil detail и исходник с одинаковой камерой. При опасном перевороте граней сила понижается, затем операция отклоняется. Перенос формы не гарантирует сохранения каждого фолликула, UV или весов. Исходник остаётся в проекте.

### mcp.25

The explicit bridge build also accepts project RPC over the bound SculptSessionService
from dev.local.mcpagent (release signing certificate pinned, same user, unique UID).
The service checks each transaction. It shares the existing listener, pending request
and reply cursor, and exposes only status/open/exchange/poll/recover. DUMP and shell UID
are still required on the ADB provider. No system shell, screen capture or Android input
is available through the project binder. Re-signed forks must update both app pins.

### mcp.26

Use `mane_groom` on round or ribbon guide Parts, for example
`{"ids":"81 82","count":64,"width":0.12,"lift":0.23,"seed":17,"name":"Cheek wisps"}`.
A separate mesh follows the guides' taper, roll, twist and mirror at creation.
It is a snapshot. Keep the guides and regenerate after changing them.
Each wisp costs 196 triangles, capped at 300k per command. Undo removes the
new mesh. Use different seeds for successive layers.

### mcp.27

* Find a short list before choosing a brush, e.g. `brush_list {"query":"hair","compact":true,"limit":8}`. Pass a specific brush per stroke. Use Smooth only to relax a surface.
* Prefer `mane_groom {"names":"Malar fall|Temple arc"}`. Numeric IDs are session-local. Changed geometry requires explicit `original:true` to follow the stored guide. Linked transforms are applied.
* Use `tube_repath` with a complete list of x,y,z,r control points for one rebuild and one undo instead of moving one point per command.

### mcp.28

Use `place_parts {"names":"Guide|Coat","scale":0.94,"pivot":"0,0,0"}` to adjust
a whole assembly without baking guide edits. All names are verified before
any changes. Undo is per Part. Points in tube_repath remain local, and
mane_groom applies the new placement when building a fresh mesh.

### mcp.29

* `stroke brush=Paint color=#bd8140 points=0,0,1 radius=0.04 strength=0.6` paints front-facing vertices on the active editable paint layer in one undo step. Use `paint_target target=vertex` first if targeting a texture. Omitting color uses the current palette. The inline colour does not change the palette. Sculpt-only filters visible_only, surface_distance and contact_facing are rejected.
* `texture_views indices="0 1" mirror_side=true balance=true` uses the same orthographic side photo for both profiles in a single blend. Requires exactly one unrotated side view. Use only for symmetric features. The opposite projection tests visibility against the actual mesh and leaves calibration unchanged.

### mcp.30

* To extend a character at bind without losing previously painted weights or animation keys, use `skeleton_extend joints="BrowL,Head,-0.4,0.7,1|BrowR,Head,0.4,0.7,1"`. New controls start at identity with no influences. Use skeleton_weight on selected areas or skeleton_follow for editable accessories.
* With an active skinned mesh at bind, use `skeleton_follow joint=Head names="Fringe|Crown"` to carry unskinned Parts in project poses and samples. Give each Part a unique stable name, use a single skeleton for those Parts, and pass an empty joint to detach. Transforms are applied without flattening guides or painting over textures. Followers are project placements, not GLB skin weights.
* `skeleton_clip action=key time=1 turns="Head,-12,0,0|Jaw,31,0,0"` stores a complete key without deforming the current scene. Unlisted joints use bind rotations. Omit turns to capture the current pose. Inspect with action=sample, then skeleton_reset.

### Local corrections for moving surfaces

In mcp.33, capture a single orthographic tile of the posed part, edit its colour without changing the crop, and pass its 16 space-separated `world_to_clip_columns` to `texture_project view_proj=...` with `edge_fade=0.1`. Omit view and margin. Keep the same placement, pose and camera. Preserve neighbouring parts with masks because the occlusion check only considers the active mesh. Confirm the projection from both sides before saving.

* Use `mask_region min="0.28,-0.73,1.03" max="0.57,-0.38,1.45" mirror_x=true feather=0.04` in local mesh space. The optional `group` excludes shared boundary vertices. The optional `color="#ffffff" tolerance=0.12` filters vertex colour before painting. The box replaces the visible mask. Empty selections fail and leave the old mask intact. Stop on failure. For sculpting the selected region use `invert=true` with the mask, then `deform_stack` and `mask_clear`. Micro surfaces require the base level.
* At bind, use a positive mask and `skeleton_smooth joint="Jaw" other="Head" iterations=6 strength=0.65` to blend just this pair across polygon edges. Other bones keep their share. A full vertex with no free slot for a missing bone stays fixed. Clear the mask and inspect the two joint channels with `sculpt_sections` and a pose sweep.
* For a corrective needed only at intermediate poses, use `skeleton_driver layer="Fold" joint="Jaw" axis="x" start=4 end=18 release=38`. The layer peaks at 18 degrees and fades smoothly to zero at 38. Negative rotations use negative angles increasing in magnitude. Omitting release keeps the original plateau.

### mcp.32 — recover data on a rebuilt surface

* Keep originals hidden in a named project. At bind, give both source and rebuilt part identity placement. Use live IDs from the same open document. Supply the current review version and expected target ID. Operations are explicit to keep new cavities independent of the exterior.
* `sculpt_sections axis=x center="0,-0.5,1.35" radius=0.65 channel=weight joint=Jaw` returns a 512px local slice. Blue means zero and red means one. Use channel=mask before editing, or outline for the contour. X sections show Z right and Y up. Y sections show X right and Z down. Z sections show X right and Y up. Omit center for five equidistant slices. No scene changes.
* `skeleton_transfer source_id=12 distance=0.015 group=1` interpolates the nearest similarly facing weights, keeping the strongest four normalized influences. Bind the new part to the source figure first. With masked_only=true mask strength controls how much to replace. Omit group for all visible vertices. Inspect the mouth in section before posing.
* After a weld, bind a blank target to the source skeleton and use `skeleton_transfer source_id=12 distance=0.015 layers=true` to recover sculpt layers and skin together. The visible bind shape stays unchanged. Reassign the returned source curves with `skeleton_driver` under the final unique part name.
* `texture_reproject source_id=12 distance=0.015 group=1 size=2048 layer="Exterior"` restores the composited Base Color into a separate editable layer. Supply non-overlapping destination UVs, preferably a fresh uv_auto on the rebuilt copy. On first projection the target vertex paint becomes the base. Mask the areas to protect. This does not transfer roughness or normals. Distance is local, with falloff over the last 30 percent. Inspect grazing views.
* Sculpt a corrective on a uniquely named layer. Set its weight to 0 in bind pose, then `skeleton_driver layer="Nose fold" joint=Muzzle axis=x start=4 end=22`. The strength follows signed local twist with a smooth ramp on skeleton_pose, skeleton_clip sample, and reset. Use negative endpoints for the other direction. Use remove=true and the layer name at bind to detach. Keep part and layer names unique and stable. Curves are project settings. Drivers do not bake into GLB animation.

For a moved rigid follower, reset the rig and detach the part with skeleton_follow first. On a unique mesh use skeleton_bind with source_id, rigid and bake_placement=true. This applies translation, rotation and positive uniform scaling to the mesh and its sculpt layers without UV repacking. Undo restores placement and mesh together. Linked copies, reflected or sheared placements, multires, micro detail, stored selection sets and arrays require separate preparation.

In the connected Android AI view, manual input is for camera navigation. Drag with one finger or the pen to orbit. Use two fingers to pan and pinch to zoom. Mouse middle drag pans and right drag zooms. Canvas taps, pen eraser presses, multi-finger undo/redo taps and brush adjustment gestures do not edit the document. The Editor button restores the normal manual tools while retaining the live connection. Native agent operations still use the command registry.

Setting part or folder visibility explicitly ends any saved Solo layout. For older projects with a stale Solo snapshot, explicitly confirm a visible part before isolating another part.
