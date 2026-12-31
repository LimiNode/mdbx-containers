# Матрица покрытия таблиц sync

Это источник истины для sync v0.1. Raw transport переносит physical DBI
operations, не десериализует table value и применяет captured `storage_key` /
`value` через `SyncEngine::handle_push()`. Explicit logical adapter-ы имеют
собственный ordered delivery protocol и durable outbox. После завершения raw
round worker с `SyncWorkerOptions::enable_logical_delivery` может передать этот
outbox через peer, поддерживающий logical delivery.

## Матрица

| Wrapper | Статус v0.1 | Операции захвата | Семантика применения | Основные tests |
| --- | --- | --- | --- | --- |
| `KeyValueTable<K, V>` | Поддержан | `Put`, `Delete`, `ClearTable`; point/bulk/range erase/clear. | Raw key/value bytes replay-ятся в destination DBI с captured DBI flags. | `test_sync_capture`, `test_sync_replication`, `test_sync_engine` |
| `VersionedKeyValueTable<K, V>` | Узкий LWW v1 | Только point `insert_or_assign` и `erase`, каждая с non-empty application source version. | DBI постоянно регистрируется; именно при `ConflictPolicy::LastWriterWins` source-version bytes упорядочивают конкурирующие операции, равные версии разрешаются origin `NodeId`. Tombstone не даёт stale put воскресить delete. | `test_sync_engine` |
| `KeyTable<K>` | Поддержан | `Put`, `Delete`, `ClearTable`; insert/erase/range erase/clear. | Raw key bytes replay-ятся с empty value. | `test_sync_capture`, `test_sync_engine`, `test_sync_replication` |
| `ValueTable<V>` | Поддержан | `Put`, `Delete`, `ClearTable`; set/insert/update/erase/clear. | Replay singleton physical key и serialized value bytes. | `test_sync_capture`, `test_sync_replication` |
| `SequenceTable<V>` | Поддержан | `Put`, `Delete`, `ClearTable`; append/`insert_or_assign`/erase/clear. | Replay stable `uint64_t` sequence key и value bytes. | `test_sync_capture`, `test_sync_replication` |
| `MetadataTable` | Поддержан | `Put`, `Delete`; захватываются все typed setter-ы, `set_schema_version()` и `erase()`. | String key и tagged value bytes replay-ятся в один DBI. Typed getter-ы после apply сохраняют fail-closed проверку типа и payload. | `test_sync_capture`, `test_sync_replication` |
| `VectorStore` | Raw + limited logical adapter | Raw через internal `SequenceTable`/`KeyValueTable`; logical schema-v1: add/erase/clear ids, embeddings, text, metadata с explicit record id. | Raw replay physical member-table operations; logical apply проверяет adapter marker, record state и embedding dimension. `commit_to_outbox()` atomically публикует frame для capable peer. Один назначенный/external-serialized writer. | `test_sync_capture`, `test_sync_replication`, `test_vector_store_logical_adapter` |
| `AnyValueTable<K>` | Отложен | Нет `ChangeOp`. | Не применяется как typed heterogeneous table. | negative `test_sync_capture` |
| `KeyMultiValueTable<K, V>` | Logical schema-v3 + automatic capture | Нет raw `ChangeOp`. | `bind_key_multi_value_logical_capture()` постоянно привязывает DBI к receiver-neutral dataset; supported calls atomically добавляют schema-v3 frame в `LogicalJournalStore`, routing materializes receiver route позднее. Missing runtime binding, public suppression, legacy sessions и caller raw writable txn fail closed. | `test_key_value_logical_adapter`, negative `test_sync_capture` |
| `KeyOrderedMultiValueTable<K, V>` | Automatic schema-v1 + limited ordered adapters | Нет raw `ChangeOp`. Schema-v1 capture: append/insert; schema-v2: `AppendElement`, `EraseElement`. | Один назначенный ordered origin. Schema-v1 журналирует обычный append/insert и отвергает destructive calls; schema-v2 хранит element id/tombstone и поддерживает bounded destructive capture. | `test_key_value_logical_adapter`, `test_key_ordered_multi_value_destructive_state`, `test_key_ordered_multi_value_destructive_adapter` |
| `HashedKeyValueStore<K,V,H,Layout>` | Отложен | Нет `ChangeOp`. | Отложена identity mapping logical key и hash index. | negative `test_sync_capture` |

## Атомарное создание таблиц и raw-репликация

При фиксации транзакции записи новые имена DBI и начальные строки
`KeyValueTable::create_only` публикуются вместе **на исходном узле**.
Если подключён захват raw-операций:

- Каждая начальная строка добавляет `Put` в пакет транзакции. При откате
  не публикуется ничего. Создание только пустых DBI не формирует пакет и
  не расходует номер последовательности источника.
- При инкрементальном применении получатель может создать DBI для
  захваченной операции с её физическими флагами. Поэтому строка версии
  схемы может прийти **без** обязательных пустых DBI. Создайте их локально
  или инициализируйте свежую реплику через
  [`CompleteUserDatabase`](../docs/sync-recovery-RU.md): в состав снимка
  входят и пустые именованные пользовательские DBI с их флагами.
- До начала обслуживания запросов проверьте вместе обязательные имена,
  флаги, кодеки и схему. Одного маркера готовности недостаточно. Raw sync
  не устанавливает пользовательские компараторы, не воспроизводит удаление
  и повторное создание таблиц и не выполняет миграции. `ClearTable` удаляет
  записи, а не DBI.
- Ни один из этих путей не переносит счётчик `TableSequence` источника.
  Этот локальный счётчик DBI не связан с реплицируемыми записями
  `SequenceTable` или нумерацией пакетов источника. Учитывайте существующие
  идентификаторы до выдачи новых на восстановленном узле.

`test_sync_table_bindings` сравнивает инкрементальный и полный импорт
из одной базы. Если управляемый sync первым открывает DBI, см. также
раздел «Atomic setup and strict reopen» в
[руководстве по API таблиц](table-api-guide.md).

## Контракт поддержанного capture

После переподключения пересоздайте область захвата, аккумулятор, таблицы и
адаптеры. `VersionedKeyValueTable` отклоняет старую обёртку, даже если имя
её DBI уже зарегистрировано как версионное в заново открытом окружении.

В пределах одного raw batch удаление последнего ключа или очистка DBI не
удаляет саму таблицу. Для следующих операций сохраняйте проверенный при
preflight handle. Повторное открытие пустой таблицы с флагами создания
может незаметно изменить порядок ключей, если старый отправитель не передал
`MDBX_INTEGERKEY`. Сценарии `test_engine_legacy_delete_put` и
`test_engine_legacy_clear_put` в `test_sync_engine` проверяют сохранённые
флаги, данные, cursor и replay после повторного открытия environment.
Правило сохраняет существующий порядок, но не восстанавливает отсутствующую
схему.

Raw replay сохраняет байты, но не обязательно логические ключи. Нужны
совместимые кодеки и диапазоны значений на обоих узлах. См.
[матрицу числовых ключей и тесты репликации](numeric-key-compatibility-RU.md).

Экспериментальный режим проверяемых карт (раздел «Checked map setup» в
[руководстве по API таблиц](table-api-guide.md))
не допускает Sync. Это касается и прямых preflight, apply, сессий захвата
логического адаптера карт и подавления захвата без движка. Не переходите
на нативные handle или открытие без проверок. См. `storage_catalog_test`.

Для равных по компаратору ключей обычный `KeyValueTable` при записи и
удалении передаёт **физический** ключ существующей записи, а не другое
написание. Это относится и к удалению в `KeyTable`, записи в AnyValue,
метаданные и многозначные таблицы. Версионированное изменение отклоняет
другое написание существующего ключа; для логического захвата приложение
должно предоставить канонические идентификаторы. Если у получателя raw
равному ключу соответствуют иные байты, запись или удаление отклоняются;
глобальный apply возвращает `PhysicalKeyMismatch`. Откатите весь writer:
конфликт может зависеть от предыдущих операций и запрещает commit. ACK не
доказывает одинаковость компараторов. Задайте одинаковый порядок на обоих
узлах до доступа, в том числе после повторного открытия. Не смешивайте
исторические пакеты с различными представителями. Для версионированных
идентификаторов нужен один канонический набор байтов даже после удаления
(tombstone); пользовательское равенство его не заменяет. См. `equivalent_key_test`.

Подключите capture к пишущему connection, предпочтительно `SyncCaptureScope`,
и используйте обычный table API. Одиночная захваченная запись создаёт один
локальный пакет, а записи в нескольких поддерживаемых таблицах в общей
транзакции — один атомарный пакет.
Read/scan/search не захватываются; remote apply фиксирует одну page в одной MDBX
transaction. Captured DBI name/flags и physical key/value bytes должны быть
достаточны для открытия или проверки destination DBI без table-specific decode.

Если после успешной записи в MDBX не удалось подготовить, проверить,
передать или сохранить обязательное событие, commit управляемой транзакции
блокируется. Повторный commit не вызывает новый flush. Нужен rollback
или уничтожение объекта транзакции. Ошибка **до** мутации (в том числе
при копировании ключа курсора до удаления) сама по себе не отменяет ранее
захваченные изменения. Гарантия относится к каждой мутации, а не к откату
произвольной части группового вызова.

`test_key_value_capture_preparation` и `test_table_capture_failures`
используют настоящие транзакции и накопитель изменений, имитируют отказы
выделения памяти, ошибки приёмника и flush. После переоткрытия проверяются
и пользовательские данные, и сохранённые события.

| Семейство | Проверки |
| --- | --- |
| `KeyValueTable`, `KeyTable` | Точечные запись и удаление, групповые операции, reconcile, копирование ключа до и после удаления в диапазоне, clear. |
| `ValueTable` | Исключение из функции обновления до записи; set, insert, update, erase и clear. |
| `SequenceTable` | Переполнение до append; append, append-many, set, erase и clear. |
| `MetadataTable` | Формирование значения с тегом до записи и его копирование после неё; erase. |
| Raw `VectorStore`, версионные операции | Собственная транзакция откатывается, повторный commit вызывающему недоступен. Проверяются все DBI коллекции или ревизии и tombstone, а также журнал. |
| Типизированные логические сессии | Откат, копирование кадра, отказ outbox после записи, ошибка pre-commit, запрет повторного commit и успешная новая доставка. Где доступно, проверяется и копирование в выходной вектор. Векторный ID исключён из raw capture вместе с остальными тремя DBI. |
| Автоматический логический capture | Частичное удаление дубликатов, ошибки привязки и кодека после мутации, сбой raw и последующего логического flush, откат при нехватке памяти, отказ неподдерживаемых операций. |

`test_writer_capture_handoff` приостанавливает discard после имитации
терминальной ошибки commit или rollback, пока другой поток получает нативную транзакцию
записи. При включённом sync соединение откладывает привязку нового writer
до завершения raw и logical discard, даже если MDBX повторно выдал тот же
адрес. Из discard нельзя обращаться к транзакции, открывать или ждать
другой writer. После переоткрытия тест проверяет данные, декодированные
raw-пакеты и хвост логического журнала.

Для управляемого writer действие `SyncCaptureSuppressionScope` заканчивается
при разрушении guard или завершении транзакции — что наступит раньше.
То же правило действует для внутреннего подавления при logical apply.
Поздний деструктор не снимает вложенное подавление следующего writer.
Соединение должно пережить guard. Для неуправляемого handle нет уведомления
о завершении: закройте scope до окончания нативной транзакции. Запись через
неуправляемую транзакцию при активном capture по-прежнему запрещена.
Тест передачи writer проверяет данные и точный состав пакета после
переоткрытия при commit, rollback, выходе без commit и терминальной ошибке.

Проверены конкретные точки отказа, а не произвольные сбои аллокатора,
файловой системы или процесса. Отложенные семейства остаются локальными.

`VersionedKeyValueTable` вне общего raw contract: каждая point operation владеет
automatic write transaction, подавляет ordinary capture и создаёт один
versioned raw `ChangeOp`. DBI постоянно зарегистрирован в
`_mdbxc_versioned_dbis`; direct raw writes, clear/range/bulk и generic logical
writes fail closed. Full snapshot не включает registered DBI; registry и
`_mdbxc_identity_index` занимают два named DBI, index удерживает delete
tombstone. Операции требуют initialized sync identity и attached
`ThreadLocalChangeAccumulator`; передача одной source version без этих условий
не образует применимую LWW операцию.

Durable lookup в `Connection` продолжает действовать и без живого `SyncEngine`:
его нельзя обойти подавлением capture. Остальные DBI того же LWW engine работают
по обычному raw contract.

## Logical и отложенные правила

`_mdbxc_sync_schema` хранит явные application schema id, logical kind, schema
version и owned DBI names как canonical sorted unique set. `LogicalChange`
несёт opaque adapter-owned payload, а `LogicalTableRegistry` до вызова adapter-а
проверяет полный schema tuple и reserved flags в two-phase preflight/apply.
Direct logical frames доставляет сам caller: они не попадают в raw pull/push.
`KeyValueTableLogicalAdapter`, `KeyTableLogicalAdapter` и
`VectorStoreLogicalAdapter` — opt-in helpers с typed capture; их outbox worker
доставляет только logical-capable peer-у, не raw pull/push.

Новой deferred таблице нельзя добавлять `record_op()` без persistent schema,
wire representation, adapter, apply validation/reconstruction, transaction
rollback owner, capture/round-trip/negative tests. Partial capture создаёт
скрытое logical divergence.

`KeyMultiValueTable` поддерживает ограниченные unordered schema v1/v2/v3,
включая batch append, reconcile и bounded range erase, но raw capture и general
concurrent destructive updates отложены. Обычный неограниченный
`erase_range()` для bound DBI не поддерживается. `KeyOrderedMultiValueTable`
schema-v1 append-only: durable binding журналирует обычные `append`/`insert`, в
том числе batch append, а destructive table calls отвергаются. Schema-v2
использует `OrderedElementId`, Live/Tombstone и single-origin destructive
capture; она также поддерживает `replace_with()` для одного назначенного
origin. Direct logical frame и unordered delivery для обеих схем fail closed.
Baseline import, multi-origin history, tombstone pruning и compaction остаются
отложенными. Migration v1→v2 требует отдельной миграции occurrence, auxiliary
state, durable binding и journal/delivery state; marker version сам по себе её
не выполняет.

`KeyMultiValueTableLogicalAdapter` до мутации отвергает truncated pair payload,
oversized declared length, trailing bytes, payload-bearing clear и unknown
opcode. Для любой новой deferred table требуется persistent logical schema и
`SchemaRegistryStore` record, wire representation со всеми table-specific
metadata, `ILogicalTableAdapter` с preflight/apply, reconstruction/validation
на receiving стороне и owner transaction, который rollback-ит whole apply при
failure или exception.

Для `VectorStore` реплики используют одинаковое collection name и compatible
embedding serialization. Vector metric — local query configuration, а не
logical schema state; для одинакового search ranking приложения задают тот же
metric на каждой реплике. Remote apply invalidates RAM index уже открытого
store через connection generation; rebuild выполняется лениво перед следующим
index-dependent operation. Если восстановление RAM-индекса при откате
логической сессии не удалось, индекс остаётся устаревшим. Поиск должен
сначала восстановить его из сохранённых данных, чтобы не использовать
отменённые ID. Collection с existing logical schema marker нужно
открывать через `VectorStoreLogicalAdapter::open_store_for_schema()`: он не
создаёт отсутствующие DBI и fail-closed для incompatible storage.

Raw путь реплицирует четыре internal DBI `VectorStore`: ids, embeddings, text и
metadata. Logical schema-v1 add/erase/clear работает с явными record id и
проверяет все четыре DBI до мутации; erase сохраняет ids marker как high-water
allocation, а clear очищает все четыре DBI. Ни raw, ни logical путь не являются
distributed id allocator-ом или conflict resolver-ом: для collection нужен один
назначенный либо внешне сериализованный пишущий узел.

Schema-v2 `KeyOrderedMultiValueTable` bounded `erase_at`, key/value erase и
clear разворачивают полный canonical-codec selector result в deterministic
exact-id operations до мутации. Candidate-expansion и inspected-record bounds
охватывают всю операцию, включая оставшиеся reads во время mutation. Default
resolver выполняет complete reverse validation; opt-in transaction-bound proof
ограничивает полный materialized ID set и может повторно использоваться только
доверенными selector calls с отдельным budget; session token непереиспользуем.
Stale/foreign proof fail closed. Native
commit-error cleanup после ordered capture имеет deterministic test-only
coverage; это не заявление о real storage-I/O fault injection.

## Проверка

При table capture запускайте в C++11/C++17 `test_sync_capture`,
`test_sync_table_bindings`, `test_transaction_table_capture`,
`test_key_value_capture_preparation`, `test_sync_replication`, `test_sync_engine`,
`test_sync_randomized`; для
transport/worker изменений добавляйте `test_http_transport`,
`test_websocket_transport`, `test_sync_worker` и wrapper tests затронутых
типов.
