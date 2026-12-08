# RayLink Server Plugin API для Lua

API предназначен для доверенных Lua-скриптов выделенного сервера мира RayLink. Он даёт доступ к игрокам, картам, чату, серверным командам, сохранениям и денежным наградам. Lua-скрипты ядра находятся в `gamedata/scripts/`. Движок предоставляет функции в таблице `coop`, а [модуль `coop_srv_plugins`](gamedata/scripts/coop_srv_plugins.script) ведёт обработчики команд, таймеры, их статистику и сохранение квитанций наград.

## Подключение скрипта

1. Разместите `my_plugin.script` в `RayLink-Engine/gamedata/scripts/` и включите его в серверную сборку вместе с `coop_srv_plugins.script` и соответствующим бинарником движка.
2. Определите в скрипте `on_game_start()`. Его вызовет [`axr_main`](gamedata/scripts/axr_main.script) при загрузке скриптов. Проверяйте роль через `coop.is_dedicated()` и доступность нужных методов через `type(coop.plugin_players) == "function"`.
3. Подпишитесь на нужные события через `RegisterScriptCallback(name, handler)`. Перед подпиской вызовите `AddScriptCallback(name)`. Повторное объявление в `axr_main` сохраняет существующих подписчиков, поэтому этот приём работает независимо от порядка `on_game_start`.
4. Регистрируйте команды и запускайте таймеры после старта сессии. После нового старта регистрируйте их снова.

Вызовы Lua выполняются в игровом потоке сервера. Для команд и таймеров обёртка перехватывает Lua-ошибки и замеряет длительность вызова. Длительный обработчик задерживает серверный кадр, поэтому короткие обработчики особенно важны для чата и переходов.

## Идентификаторы

| Поле | Тип | Срок действия |
|---|---|---|
| `session_slot` / `peer` | Число | Сетевой слот. Может достаться другому игроку после отключения. |
| `connection_id` | Строка десятичных цифр | Конкретное подключение в текущем процессе сервера. Сохраняется при смене карты и меняется при переподключении. Храните строкой, чтобы сохранить точность ID. |
| `join_generation` / `generation` | Число | Конкретный подтверждённый вход персонажа. `0` означает отсутствие готового входа. Для действий после перехода запросите свежий снимок. |
| `avatar_id` / `character` | Число | ID экземпляра персонажа в движке. |
| `level_id` | Число | ID локации в графе мира. |
| `session_serial`, `world_generation` | Числа | Значения `coop.session_identity()`. Используйте пару для обнаружения смены сессии или замены мира. |
| `world_epoch` | Число | Сетевая эпоха мира. Эпоху из событий карт можно сравнить с `coop.plugin_server_status().world_epoch`. |

Для личного сообщения при загрузке и для кика используйте `session_slot + connection_id`. Для действия с готовым персонажем используйте `session_slot + join_generation`.

## Игроки, карты и статус

| Вызов | Результат |
|---|---|
| `coop.plugin_players()` | Массив подключённых игроков. Поля `session_slot`, `connection_id`, `nick`, `ready`, `join_generation` и, после подтверждения входа, `level_id` и `level_name`, если они известны. |
| `coop.plugin_maps()` | Массив записей серверов карт. Поля `level_id`, `level_name` при наличии, `state`, `ready`, `assigned_players`. |
| `coop.plugin_server_status()` | Таблица с `active`. При активной сессии дополнительно содержит `connected_players`, `ready_players`, `max_players`, `running_maps`, `session_serial`, `world_epoch`. |
| `coop.join_generation(peer)` | Текущее поколение завершённого входа или `0`. |
| `coop.session_identity()` | `session_serial, world_generation`. |
| `coop.session_info()` | Общий снимок сессии движка, включая сырой список `players`. Для нового серверного плагина удобнее `coop.plugin_players()`. |

Вне активного дедикейтеда снимки игроков и карт пусты. Возможные состояния карты: `off`, `starting`, `ready`, `serving`, `draining`, `stopping`, `lost`. `ready` карты означает готовность процесса принимать игроков. `assigned_players` включает игроков, которые ещё загружаются. Когда у карты есть отчёт, запись также содержит:

| Поле | Единицы и значение |
|---|---|
| `frame_interval_avg_ms` | Средний интервал между кадрами по последнему отчёту, в миллисекундах. |
| `frame_interval_max_ms` | Максимальный интервал между кадрами за тот же период, в миллисекундах. Интервал включает ожидание до следующего кадра. |
| `private_memory_mb` | Память процесса карты, `PrivateUsage`, в МиБ. |
| `online_objects` | Число объектов, которые карта удерживает у себя по данным слоя передачи ALife. |

```lua
for _, player in ipairs(coop.plugin_players()) do
    printf("#%d %s: %s", player.session_slot, player.nick,
        player.level_name or (player.ready and "локация неизвестна" or "загрузка"))
end
```

## Чат

| Вызов | Аргументы и результат |
|---|---|
| `coop.plugin_chat_broadcast(text)` | Рассылает текст всем подключённым игрокам. Возвращает `true` или `false, reason`. |
| `coop.plugin_chat_tell(peer, generation, text)` | Личное сообщение игроку с готовым входом. Возвращает `true` или `false, reason`. |
| `coop.plugin_chat_tell_connection(peer, connection_id, text)` | Личное сообщение по подключению. Доступно до завершения загрузки персонажа. Возвращает `true` или `false, reason`. |
| `coop_srv_plugins.tell_connection(player, text)` | Обёртка принимает запись игрока из снимка или таблицу с `session_slot` и `connection_id`. |
| `coop.plugin_chat_history([limit])` | До `limit` записей `{ nick, text, time_ms }` от старых к новым. По умолчанию до 128. `limit` — целое от 0 до 128. Неверный аргумент вызывает Lua-ошибку. |

Текст сообщения должен быть непустой строкой до **512 байт** без встроенного `NUL`. `true` означает передачу в механизм отправки. Отдельного клиентского подтверждения доставки API не возвращает. История содержит публичные сообщения текущей сессии, очищается при остановке и запуске и хранится в памяти. Личные сообщения и перехваченные серверные команды в неё не записываются. `time_ms` — время по часам движка.

Коды отказа отправки: `server_inactive`, `invalid_text`, `text_too_long`. Адресные методы дополнительно могут вернуть `invalid_player` или `player_not_connected`. Для отправки по поколению входа также возможны `invalid_generation`, `player_not_ready`, `stale_player`. Для отправки по подключению — `invalid_connection`, `stale_connection`, `send_failed`.

```lua
local player = coop.plugin_players()[1]
if player then
    local ok, reason = coop_srv_plugins.tell_connection(player, "Сервер готов.")
    if not ok then printf("chat: %s", reason) end
end
```

## Команды и действия оператора

| Вызов | Аргументы и результат |
|---|---|
| `coop_srv_plugins.register_command(name, handler[, access[, owner]])` | Регистрирует имя в ядре и обработчик в Lua. Возвращает числовой токен или `false`. `access` принимает `player` по умолчанию или `operator`. `owner` — строка группировки статистики, по умолчанию имя команды. |
| `coop_srv_plugins.unregister_command(name, token)` | Снимает зарегистрированный обработчик и его имя. Возвращает `true` при успехе. |
| `coop.plugin_register_command(name[, access])` | Регистрирует только имя и права в ядре. Возвращает токен или `false`. |
| `coop.plugin_unregister_command(name, token)` | Снимает только регистрацию в ядре. Старый токен не может снять новую регистрацию с тем же именем. |
| `coop.plugin_is_operator(peer, connection_id)` | Возвращает `true`, если это актуальное подключение с правами оператора. |
| `coop.plugin_kick(operator_peer, operator_connection_id, target_peer, target_connection_id, reason)` | Проверяет оба подключения и права оператора, затем вызывает штатный кик. Возвращает `true` или `false, reason`. |
| `coop_srv_plugins.kick(operator, player, reason)` | Обёртка принимает две таблицы с `session_slot` и `connection_id`. |

Имя команды пишется без `/` и содержит 1–32 символа `a–z`, `0–9` или `_`. Игрок вводит `/name` или `/name аргументы`. Ядро отделяет имя по первому пробелу и передаёт остаток одной строкой. Команда проходит штатный лимит чата. Зарегистрированная команда перехватывается, даже если игрок ещё загружается или не имеет нужных прав. В этих случаях она не исполняется. Незарегистрированная строка остаётся обычным чатом. `/where` уже зарегистрирована модулем как пример.

Сигнатура обработчика: `handler(peer, generation, args, connection_id)`. Для операторской команды Lua-модуль повторно проверяет права перед вызовом. Для кика `reason` — непустая строка до 256 байт без `NUL`. Возможные отказы: `server_inactive`, `not_operator`, `stale_connection`, `protected_player`, `invalid_reason`. Lua-обёртка также возвращает `invalid_player`, если вместо записи передан аргумент другого типа.

```lua
-- Вызвать после coop_plugin_session_started.
local token = coop_srv_plugins.register_command("online", function(peer, generation, args, connection_id)
    local status = coop.plugin_server_status()
    coop.plugin_chat_tell_connection(peer, connection_id,
        string.format("В сети: %d / %d", status.connected_players, status.max_players))
end, "player", "example")

-- При выгрузке плагина внутри сессии.
-- if token then coop_srv_plugins.unregister_command("online", token) end
```

Пример операторского обработчика. Вызов `/server_kick 5` ищет актуальное подключение в слоте 5. Ядро ещё раз сверяет идентификаторы перед отключением.

```lua
-- Вызвать после coop_plugin_session_started.
coop_srv_plugins.register_command("server_kick", function(peer, generation, args, connection_id)
    local target_slot = tonumber(args:match("^%s*(%d+)%s*$"))
    if not target_slot then
        coop.plugin_chat_tell_connection(peer, connection_id, "Использование: /server_kick <слот>")
        return
    end

    local operator = { session_slot = peer, connection_id = connection_id }
    for _, player in ipairs(coop.plugin_players()) do
        if player.session_slot == target_slot then
            local ok, reason = coop_srv_plugins.kick(operator, player, "Отключён оператором")
            if not ok then coop_srv_plugins.tell_connection(operator, "Кик отклонён: " .. reason) end
            return
        end
    end
    coop_srv_plugins.tell_connection(operator, "Игрок не найден.")
end, "operator", "moderation")
```

## Сохранение и награды

| Вызов | Аргументы и результат |
|---|---|
| `coop.plugin_request_save()` / `coop_srv_plugins.request_save()` | Ставит запрос сохранения. Возвращает числовой ID запроса или `nil, "server_inactive"` / `nil, "save_busy"`. Результат приходит событием. В очереди может ждать один запрос плагина. |
| `coop.plugin_grant_money(peer, generation, amount, operation_id)` | Начисляет денежную награду через серверный учёт. `amount` — положительное целое в пределах лимита экономики. `operation_id` — строка длиной 1–128 байт. Возвращает фактическую прибавку к балансу, включая возможный `0`, или `nil, reason`. |

Для наград используйте уникальный ключ бизнес-операции, например `my_plugin:quest:42:reward`. Повтор той же операции с тем же игроком и суммой возвращает исходную прибавку. Для повтора после переподключения передайте свежий слот и поколение, сохранив `operation_id`. Ядро сверяет принадлежность квитанции по дайджесту ключа игрока. Повтор с другим игроком или суммой даёт `operation_conflict`.

Квитанции сохраняются в данных мира через `save_state` и восстанавливаются через `load_state`. Защита после перезапуска относится к последнему успешно записанному и загруженному сейву. Журнал вмещает 4096 квитанций. При заполнении новые операции дают `operation_limit`, старые повторы по-прежнему возвращают результат. Другие отказы: `server_inactive`, `invalid_arguments`, `stale_player`, `no_character`.

```lua
local function grant_quest_reward(player, quest_instance)
    local operation_id = "my_plugin:quest:" .. tostring(quest_instance) .. ":reward"
    local added, reason = coop.plugin_grant_money(
        player.session_slot, player.join_generation, 500, operation_id)
    if added == nil then return nil, reason end

    local request_id, save_error = coop_srv_plugins.request_save()
    if not request_id then printf("save request: %s", save_error) end
    return added, request_id
end
```

## Таймеры и диагностика

| Вызов | Результат |
|---|---|
| `coop_srv_plugins.after(delay_ms, handler, owner)` | Однократный таймер. Возвращает ID или `nil`. |
| `coop_srv_plugins.every(delay_ms, handler, owner)` | Периодический таймер. Возвращает ID или `nil`. |
| `coop_srv_plugins.cancel_timer(id)` | Возвращает `true`, если существующий таймер снят. |
| `coop_srv_plugins.handler_stats()` | Снимок по имени владельца. Поля `calls`, `errors`, `last_us`, `max_us`, `total_us`. Учитывает команды и таймеры, запущенные этим модулем. |
| `coop.plugin_clock_us()` | Монотонный счётчик времени в микросекундах с первого вызова. Для измерения длительности берите разницу. |

`delay_ms` — целое от 1 до 86 400 000, `handler(id)` — функция, `owner` — строка группировки статистики. Таймеры работают от серверного кадра. При просадке кадра срабатывание может задержаться. Периодический таймер планирует следующий срок от текущего кадра, без серии вызовов за пропущенные интервалы. Лимиты модуля — 128 активных таймеров и 16 срабатываний за кадр. Таймеры и статистика сбрасываются на штатной остановке сессии.

```lua
local id = coop_srv_plugins.every(60000, function()
    local status = coop.plugin_server_status()
    printf("[metrics] ready=%d maps=%d", status.ready_players, status.running_maps)
end, "metrics")

-- if id then coop_srv_plugins.cancel_timer(id) end
```

Низкоуровневые `coop.plugin_timer_enable(bool)`, `coop.plugin_reward_snapshot()` и `coop.plugin_restore_rewards(rows)` обслуживают Lua-модуль. Первый управляет вызовом таймерного кадра. Две функции квитанций экспортируют и восстанавливают записи `{ operation_id, player_digest, amount, added }`. Для игровой логики используйте обёртки таймеров и `plugin_grant_money()`.

## События

События ядра доставляются в игровой поток через очередь. Снимок, прочитанный из обработчика, может быть новее события. Если действие зависит от подключения или входа, повторно проверьте `connection_id` или `generation`. При `coop_events_lost(count)` перечитайте актуальный снимок. Результат финального сохранения может доставляться сразу до завершения сессии, если Lua готова.

| Имя | Аргументы | Когда приходит |
|---|---|---|
| `coop_plugin_session_started` | — | После старта серверной сессии. |
| `coop_plugin_peer_connected` | `peer, nick, connection_id` | Сервер принял соединение. |
| `coop_plugin_peer_disconnected` | `peer, connection_id` | Закрылось конкретное соединение. |
| `coop_player_ready` | `peer, avatar_id, generation` | Подтверждена загрузка персонажа, включая повторный вход. Это общий callback RayLink. |
| `coop_plugin_level_changed` | `peer, previous_level, current_level, generation` | Подтверждён вход на другую карту в том же мире. |
| `coop_plugin_map_ready` | `level_id, world_epoch` | Карта стала готова принимать игроков. |
| `coop_plugin_map_retired` | `level_id, world_epoch, outcome` | Мир завершил обслуживание экземпляра карты. `outcome` — `stopped` или `lost`. |
| `coop_plugin_command` | `peer, generation, name, args, token, connection_id` | Запрос зарегистрированной команды. SDK сам подписан и вызывает зарегистрированный `handler`. |
| `coop_plugin_world_saved` | `reason, slot, request_id` | Запись сохранения завершена. `request_id` равен `nil` для штатного сохранения. |
| `coop_plugin_world_save_failed` | `reason, error, request_id` | Сохранение завершилось ошибкой, было пропущено или запрос истёк. |
| `coop_plugin_player_died` | `peer, character, seq` | Сервер принял новое решение о смерти персонажа. |
| `coop_plugin_player_revived` | `peer, character, seq` | После серверной команды подъёма пришло подтверждение живого состояния персонажа. |

`reason` в событиях сохранения — категория автосейва, например `manual`. Возможные коды `error`: `save_in_progress`, `world_not_ready`, `host_not_alive`, `temporary_slot_unavailable`, `world_not_written`, `slot_commit_failed`, `restore_in_progress`, `request_expired`, `session_ended`.

Пример отдельного `plugin_save_log.script`, который регистрирует слушателей независимо от порядка `on_game_start`:

```lua
local function on_saved(reason, slot, request_id)
    if request_id then
        printf("[save_log] request=%d slot=%s reason=%s", request_id, slot, reason)
    end
end

local function on_failed(reason, err, request_id)
    if request_id then
        printf("[save_log] request=%d failed=%s reason=%s", request_id, err, reason)
    end
end

function on_game_start()
    if not coop or not coop.is_dedicated or not coop.is_dedicated() then return end

    local function subscribe(name, handler)
        AddScriptCallback(name)
        RegisterScriptCallback(name, handler)
    end

    subscribe("coop_plugin_world_saved", on_saved)
    subscribe("coop_plugin_world_save_failed", on_failed)
end
```

## Проверка на выделенном сервере

В [тестовом плагине](gamedata/scripts/coop_plugin_api_test.script) есть команда `/api_test` с доступом `operator`. Подключите плагин в тестовой сборке и войдите оператором. `/api_test help` выводит список сценариев. Результаты `PASS`, `FAIL` и события пишутся в журнал сервера с префиксом `[plugin-api-test]`.

| Команда | Что проверить |
|---|---|
| `/api_test snapshots` | Игроки, карты, ID сессии, отчёты карт и ошибки аргументов. Запускайте после загрузки на карту. |
| `/api_test chat` | Публичное и два личных сообщения. Второй клиент должен увидеть только публичное. |
| `/api_test commands` | Регистрация, повтор имени, снятие команды и отказ по старому токену. |
| `/api_test timers` | Однократный, повторяющийся и отменённый таймер. Один обработчик намеренно выдаёт ошибку для проверки статистики. |
| `/api_test remember <слот>` и затем `/api_test stale <слот>` | Запомните подключение тестового клиента, переподключите его в тот же слот и проверьте отказ личного сообщения и кика по старому ID. |
| `/api_test save` | ID запроса и отдельное событие результата сохранения. |
| `/api_test reward CONFIRM <id>` | Награда в 1 единицу денег, повтор с той же суммой и отказ при смене суммы. Запишите сейв, загрузите его и повторите с тем же ID. Сверьте баланс в игре. |
| `/api_test kick CONFIRM <слот>` | Отключение выбранного тестового клиента. |
| `/api_test events` | Счётчики после перехода, запуска и остановки карты, смерти, подъёма и переподключения. |

Публичный чат, сохранение, награда и кик запускаются соответствующими командами. Используйте отдельную копию мира для теста экономики и сохранений. Для проверки прав вызовите `/api_test` обычным игроком. Команда должна быть перехвачена без запуска обработчика.

1. Подключить двух клиентов. Проверить публичное сообщение, личное сообщение и отсутствие личного сообщения в публичной истории.
2. Перевести одного игрока на другую карту. Сравнить `connection_id`, `join_generation` и события карты. Переподключиться и проверить отказ отправки со старым ID.
3. Зарегистрировать команду `operator` и вызвать её обычным игроком и оператором. Снять команду по токену и убедиться, что прежний токен не снимает новую регистрацию.
4. Запросить сохранение и найти результат по ID. Проверить выдачу награды дважды с одним `operation_id`, затем загрузить записанный слот и повторить запрос со свежим поколением игрока.
5. Проверить срабатывание и отмену таймеров, статистику ошибок и очистку состояния после штатного перезапуска сессии.

Реализация API: [Lua-привязки](src/xrGame/coop/coop_script.cpp), [жизненный цикл сессии](src/xrGame/coop/coop_manager.cpp), [автосохранение](src/xrGame/coop/coop_autosave.cpp), [жизненный цикл карт](src/xrGame/coop/srv/coop_mapserver.cpp).
