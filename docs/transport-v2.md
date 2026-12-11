# QXSLib 0.2.0 — универсальный транспорт и durable journal

## Границы

QXSLib предоставляет транспорт, проверку peer и bounded I/O. Прикладной
ACL, биржевые ключи, account scopes, подпись конкретных API и reconciliation
proof принадлежат потребителю (например QXSGateway), не сетевой библиотеке.
Не создаются новые библиотеки или отдельные Gateway-specific transports.

## Transport profiles

| Профиль | HTTP Client | WebSocket Client | Server |
|---|---|---|---|
| TCP/TLS | Multi + проверенные IP | Asio/Beast | Asio/Beast |
| mTLS | immutable identity exact HTTPS origin | immutable identity exact WSS origin | обязательный client CA и fingerprint |
| Unix | Multi AF_UNIX + SO_PEERCRED | Asio/Beast AF_UNIX + SO_PEERCRED | private/group pathname + UID policy |

`net::UnixEndpoint` берётся из доверенной конфигурации, не из request.
Client mode фиксирован на весь срок жизни экземпляра. Local-only profile
не допускает DNS, TCP fallback, proxy, redirects, TLS поверх Unix или URL
кроме `http://localhost/...` / `ws://localhost/...`. Peer UID обязателен,
GID опционален (effective GID, не supplementary group).

HTTP проверяет peer на свежем socket до первого HTTP byte, запрещает reuse
только для Unix HTTP. Это не влияет на экономию соединений upstream TCP/TLS.
WS local connection остаётся долгоживущим. Для mTLS один client — один
origin/identity. Ключ загружается единожды из безопасного файла. Для
ротации старый экземпляр закрывают и создают новый. Не допускается
credential fallback, redirects или ослабление проверки SAN/CA.

## Unix server policy

Default: private directory 0700, socket 0600, same effective UID.
Group: owner=euid, directory GID явно задан, 0750/0710, socket 0660,
явный UID allowlist. Supplementary groups проверяет Linux filesystem;
SO_PEERCRED UID — дополнительный admission gate. Группе не выдаётся write
на directory. Symlink components отклоняются. Не меняется process umask.

Каждый listener удерживает persistent flock. Если другой listener
уже владеет lock, `listen` возвращает `std::errc::file_exists`, даже при
разрешённом stale recovery. Исходный listener продолжает обслуживать
соединения. По умолчанию существующий pathname не заменяется. При явно включённом `unix_recover_stale` нужен
прежний lock, эксклюзивный flock, правильные owner/mode, kernel ECONNREFUSED
и повторная проверка inode. Чужой socket без прежнего lock не удаляется.
При штатном stop cleanup только своего inode.
Service UID и root — доверенная граница; не заменяет OS sandbox.

## Journal

Новый `Intent{id,fingerprint,metadata}`. `begin` атомарно сохраняет uncertain
+ metadata и выдаёт единственное dispatch permit (inserted после COMMIT).
`reserve` + CAS даёт двухфазный вариант. Terminal states: confirmed,
rejected, not_sent. `unresolved` включает reserved и uncertain;
`prune_terminal` не удаляет ни одно из них. Библиотека не повторяет
внешнюю операцию и не оценивает биржевые доказательства. Старая схема
журнала не поддерживается, отклоняется без удаления данных. Для тестов
создаётся новый SQLite file; реальные неразрешённые команды нельзя терять.

## Acceptance

Полная матрица `scripts/acceptance.py --phase all --jobs 1` включает
39 Debug / 39 Release / 39 ASan+UBSan / 37 TSan, isolation, external
consumers, invalid configs, umask, stress, final. Новый `qxslib.transport_v2`
использует настоящие HTTP/WS клиенты и сервер, Unix group socket 0660,
неверный UID, UID allowlist, binary payload и mTLS. Не требует Интернет
или root. Настоящее подключение другого Linux UID требует администратора
и отдельной multi-user среды, не выдаётся за проверенное same-UID тестом.

Документы: [net](net.md), [http](http.md), [websocket](websocket.md),
[server](server.md), [database](database.md).
