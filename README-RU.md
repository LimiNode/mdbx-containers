# MDBX-Containers

<p align="center">
  <img src="docs/logo-1280x640.png" alt="MDBX Containers logo" width="640">
</p>

[![MIT License](https://img.shields.io/badge/license-MIT-green.svg)](LICENSE) ![Platform](https://img.shields.io/badge/platform-Windows%20%7C%20Linux%20%7C%20macOS-blue) ![C++ Standard](https://img.shields.io/badge/C++-11--17-orange) [![CI Windows](https://img.shields.io/github/actions/workflow/status/NewYaroslav/mdbx-containers/ci.yml?branch=main&label=Windows&logo=windows)](https://github.com/LimiNode/mdbx-containers/actions/workflows/ci.yml) [![CI Linux](https://img.shields.io/github/actions/workflow/status/NewYaroslav/mdbx-containers/ci.yml?branch=main&label=Linux&logo=linux)](https://github.com/LimiNode/mdbx-containers/actions/workflows/ci.yml) [![CI macOS](https://img.shields.io/github/actions/workflow/status/NewYaroslav/mdbx-containers/ci.yml?branch=main&label=macOS&logo=apple)](https://github.com/LimiNode/mdbx-containers/actions/workflows/ci.yml)

[Английская версия](README.md)

> **Ветка разработки — 2.0.0-dev, не релиз.** Для разработки закрепляйте
> проверенный коммит `main`, для выпуска — точный тег на `stable`.
> [Документация выпуска](https://liminode.github.io/mdbx-containers/) ·
> [Документация разработки](https://liminode.github.io/mdbx-containers/dev/) ·
> [Выбор пакета](guides/build-and-test.md#release-channels).
> Для установленной сборки разработки нужны и `MDBXC_ALLOW_PRERELEASE=ON`,
> и `mdbx_containers_DIR`; вызывайте `find_package` без версии.
>
> **Перед обновлением с 1.x:** даже при чтении можно получить чужую запись.
> Совпадение флагов DBI и успешный `open_existing` не подтверждают кодирование
> ключей. Не пишите в непроверенную базу и не применяйте её историю raw.
> Сохраните резервную копию и изучите [совместимость числовых ключей](guides/numeric-key-compatibility-RU.md).
> Пересоберите всех потребителей вместе. Пересборка не преобразует данные.
> Задавайте параметры `Config` по именам. Теперь в нём 18 полей, последние два —
> `track_table_bindings` и `storage_mode`. Прежнее число имён в структурной
> привязке C++17 уже не подходит. По умолчанию действует `Unchecked`.

**mdbx-containers** — лёгкая заголовочная библиотека C++11/17, которая соединяет
[libmdbx](https://github.com/erthink/libmdbx) с привычными STL-подобными API.
Она сохраняет данные «ключ—значение» в MDBX и предоставляет высокую производительность
и удобные помощники для транзакций.

> Примечание  
> В этом проекте техническое качество важнее личных взглядов авторов.
> Подробнее см. [PHILOSOPHY.md](PHILOSOPHY.md).

## ⚙️ Особенности

### 🧱 API таблиц
- `KeyValueTable<K, V>` — основная таблица: одно значение на ключ, методы
  `insert`, `insert_or_assign`, `find`, `range`, `range_values`, `for_each_range`, `filter_range`,
  `lower_bound`, `upper_bound`, `range_reverse`, `erase_range`, `update`, `find_many`,
  `operator[]` и связанные помощники.
- `HashedKeyValueStore<K, V, H, Layout>` хранит одно значение на строковый или
  вектор байтов через hash-индекс и проверяет исходные байты ключа, чтобы
  корректно обрабатывать коллизии.
- `ValueTable<V>` хранит одно строго типизированное singleton-значение в
  именованной таблице: метаданные, состояние модуля, снимки и конфигурацию.
- `AnyValueTable<K>` хранит значения разных типов по выбранному вызывающим кодом
  типу и поддерживает типизированные `set`, `insert`, `get`, `find`, `get_or`,
  `update`, `contains`, `erase` и `keys`.
- `KeyTable<K>` хранит уникальные ключи со `std::set`-подобным API: `insert`,
  `contains`, `range`, `for_each_range`, `filter_range`, `lower_bound`, `upper_bound`,
  `range_reverse`, `erase_range`, `clear`, `load`, `reconcile` и связанные помощники.
- `KeyMultiValueTable<K, V>` хранит несколько значений на один ключ со
  `std::multimap`-подобным API, потоковыми и материализованными методами обхода диапазона,
  обратным сканированием, удалением диапазонов и сохранением повторяющихся одинаковых пар `(key, value)`.
- `KeyOrderedMultiValueTable<K, V>` хранит несколько значений на один ключ,
  когда текущий порядок append является частью API; повторяющиеся одинаковые значения
  остаются видимыми, а `find(key)` возвращает значения в порядке добавления.
- `SequenceTable<ValueT>` хранит значения по стабильному uint64_t id с
  append-only семантикой и разреженными индексами. Append возвращает
  стабильный id; удаление не переиндексирует следующие записи.
- `TableSequence` резервирует положительные uint64_t идентификаторы для одной
  таблицы в транзакции MDBX вызывающего кода, не сохраняя значения. Резервация
  коммитится или откатывается вместе с этой транзакцией.
- Проверка type-tag prefix в `AnyValueTable` включается явно через
  `set_type_tag_check(true)` и по умолчанию выключена для совместимости с уже
  существующими raw-записями.
- `VectorStore` — минимальное встроенное векторное хранилище для локального RAG:
  постоянное MDBX-хранилище с точным `FlatVectorIndex` в памяти.

### 🔁 Сериализация
- Автоматическая сериализация тривиально копируемых типов.
- Пользовательские типы через `to_bytes()` / `from_bytes()`.
- Поддержка вложенных STL-контейнеров, например `std::vector` и `std::list`.

### 🔒 Транзакции и потоки
- RAII-транзакции (`Transaction`).
- Повторное использование автоматических и ручных транзакций, привязанных к
  текущему потоку.
- Обычная модель: один общий `Connection` на MDBX-окружение и не более одной
  активной транзакции на поток.
- Чтобы зафиксировать новые имена `KeyValueTable` и начальные записи вместе,
  используйте [`create_only`, а после фиксации — `open_existing`](guides/table-api-guide.md#atomic-setup-and-strict-reopen).
- Для [постраничного обхода одного префикса](guides/table-api-guide.md#paginating-a-byte-prefix)
  в строковой таблице, открытой через `open_existing`, продолжайте чтение вызовом
  `scan_prefix(prefix, last_key, budget, visit, txn, false, true)`.
  Передавайте полный физический ключ. Проверка границы расходует одно обращение
  к курсору, но не списывает записи и байты соседнего префикса.
- `Transaction`, raw `MDBX_txn*` и курсоры MDBX нельзя передавать или
  использовать между потоками.
- Для открытых и зафиксированных таблиц map и set совместный доступ допустим
  только для [указанных операций и при заданных условиях](guides/table-api-guide.md#sharing-a-committed-table).
  Иначе предпочтительны экземпляры на поток или внешняя синхронизация.
- Переданный пользователем `Transaction` / raw `MDBX_txn*` также должен
  принадлежать тому же MDBX-окружению, что и таблица или engine sync,
  который его получает. Дескрипторы из другого окружения отклоняются через
  `std::invalid_argument` до использования дескрипторов DBI.
- `configure()`, `connect()`, `disconnect()` и уничтожение `Connection` — это
  операции жизненного цикла вне параллельной работы с таблицами.
- Используйте `shutdown()` для согласованной остановки: он запрещает новые
  транзакции, ждёт закрытия дескрипторов транзакций в их потоках-владельцах и
  затем отключает окружение. Используйте `shutdown_for(timeout)`, если нужно
  ограничить время ожидания.
- Используйте `disconnect()` только когда все транзакции/курсоры уже завершены;
  он возвращает ошибку `MDBX_BUSY`, а не прерывает транзакции из других потоков.
- После переподключения [заново откройте таблицы](guides/table-api-guide.md#storage-lifetime)
  и пересоздайте их `TableSequence`. Повторное использование того же объекта
  `Connection` не восстанавливает старые DBI и завершённые пишущие транзакции.
- Модель следует правилам MDBX для `mdbx_txn_begin()` и `mdbx_env_close_ex()`:
  [Transactions](https://libmdbx.dqdkfa.ru/group__c__transactions.html) и
  [Opening & Closing](https://libmdbx.dqdkfa.ru/group__c__opening.html).

### 🔄 Sync-репликация
- Экспериментальный sync включается явно: определите `MDBXC_SYNC_ENABLED=1`
  перед подключением `mdbx_containers/sync.hpp`.
- v0.1 захватывает обычные пути записи `KeyValueTable`, `KeyTable`,
  `ValueTable` и `SequenceTable`; `VectorStore` реплицируется косвенно через
  внутренние `SequenceTable` и `KeyValueTable`. Дополнительно есть подключаемый
  `VectorStoreLogicalAdapter` схемы v1 для add, erase и clear по четырём DBI
  коллекции с явными id записей. Оба режима требуют ведущего/ведомого узла либо
  внешней сериализации пишущих узлов; разрешение конфликтов нескольких пишущих
  узлов не входит
  в контракт.
- `AnyValueTable`, `KeyMultiValueTable`, `KeyOrderedMultiValueTable` и
  `HashedKeyValueStore` не имеют raw-репликации в v0.1.
  `KeyMultiValueTableLogicalAdapter` даёт подключаемый захват неупорядоченного
  мультимножества при одном пишущем узле либо причинно сериализованных обновлениях.
  Схема v1 поддерживает `insert`, нейтральный к версии пакетный `append()`, удаление
  ключа, удаление всех совпадающих значений и clear; схема v2 добавляет
  точное удаление одного значения и `reconcile()`; схема v3 добавляет ограниченный типизированный
  `erase_range()`, разложенный в точные удаления ключей.
  `KeyOrderedMultiValueTableLogicalAdapter` даёт упорядоченную доставку только
  `append()` по схеме v1 для одного назначенного origin. Его разрушающий
  адаптер схемы v2 добавляет постоянные идентичности элементов, точное удаление,
  ограниченное удаление селектором, clear и `replace_with()` одного origin.
  Прямые логические фреймы и неупорядоченная доставка для упорядоченных таблиц
  по-прежнему отклоняются. Для `AnyValueTable` и `HashedKeyValueStore` ещё нужны
  решения для тегов типов и идентичности hash-индекса.
- Для поддерживаемых таблиц прикладной CRUD-код не нужно оборачивать
  отдельными sync-вызовами на каждый метод. Прикрепите
  `ThreadLocalChangeAccumulator` к пишущему `Connection`; используйте
  `SyncCaptureScope` для ограниченных фаз записи или более низкоуровневую пару
  `attach_sync_capture()` / `detach_sync_capture()` для намеренно долгоживущего
  времени жизни захвата на уровне приложения. Вложенные области захвата должны
  завершаться строго в обратном порядке; не меняйте приёмник захвата соединения
  напрямую, пока область активна. Зафиксированные одиночные записи становятся
  одиночными пакетами sync, а явная транзакция, объединяющая несколько
  поддерживаемых таблиц, становится одним атомарным локальным пакетом.
  Вызовы чтения и поиска не захватываются. Отдельный `SyncWorker` и транспорт
  `ISyncPeer` переносят зафиксированные пакеты между узлами.
- `ConflictPolicy::LastWriterWins` имеет узкий путь «побеждает версия источника»
  для изменяемых регистров `KeyValueTable`. Используйте `VersionedKeyValueTable` для
  точечных `insert_or_assign` и `erase`, передавая непустимую каноническую
  версию источника в каждую операцию. Конструктор постоянно регистрирует этот
  DBI; каждая реплика должна зарегистрировать ту же таблицу до приёма её пакетов.
  Зарегистрированный DBI отклоняет прямые raw-записи, clear, пакетные и диапазонные
  мутации. Обычные raw DBI могут сосуществовать на том же engine. Версия остаётся
  метаданными sync, а служебные постоянные структуры хранят tombstone вместе с
  их версиями и записи регистрации. Полные снимки могут охватывать только manifest из raw DBI,
  но не зарегистрированный DBI. См. [схемы развёртывания](docs/sync-deployment-patterns-RU.md).
- При активном захвате sync мутирующие вызовы поддерживаемых таблиц должны
  использовать транзакции, созданные через `mdbx_containers::Transaction` или
  `Connection::begin()` / `commit()`. Сырой writable `MDBX_txn*`, созданный
  вызывающим кодом, не может вызвать hook захвата до commit и отклоняется до
  мутации. Сырые транзакции только для чтения, созданные вызывающим кодом,
  остаются допустимыми для операций чтения, поиска и снимка. Любое исключение
  при записи захвата или его сбросе делает транзакцию пригодной только для
  отката; повторный `commit()` отклоняется.
- Raw-догоняющее применение использует повторное применение сохранённого журнала
  изменений. Если получателю нужна уже удалённая история, он получает
  `SnapshotRequired`. `SyncWorker` может включить резервное восстановление свежей
  реплики `CompleteUserDatabase`; `ManifestOnly` является ручным режимом
  физической замены и никогда не продвигает общий raw-курсор. Полный raw-снимок
  отклоняется, когда у источника есть постоянное состояние logical sync: он не
  может безопасно восстановить метаданные логической доставки.
- `SyncEngine` предоставляет примитивы pull/push/apply,
  `register_logical_schema()` для зафиксированной настройки маркеров логической
  схемы и `migrate_logical_schema()` для явной замены маркера после точной
  предварительной проверки.
  `KeyValueTableLogicalAdapter`, `KeyTableLogicalAdapter` и
  `VectorStoreLogicalAdapter` — конкретные
  логические адаптеры для явных вызовов
  `SyncEngine::apply_logical_changes()` или более низкоуровневого
  `LogicalTableRegistry::preflight_then_apply()`. Их кодеки нагрузки отделены
  от физического формата хранения таблиц и выбираются через явные теги кодека
  вроде `KeyValueLogicalInt64Codec<long>` и
  `KeyValueLogicalStringCodec<std::string>`. Теги кодека являются частью
  контракта логической схемы; их смена требует нового id схемы или явной
  миграции маркера схемы. Обычный вызов `register_logical_schema()` всё ещё
  отклоняет смену `schema_version` под уже зарегистрированным id схемы.
  `apply_logical_changes()` перепроверяет постоянный маркер для каждой схемы до
  предварительной проверки адаптера, поэтому устаревший адаптер в памяти не
  может применять изменения после миграции маркера схемы. Целочисленная нагрузка
  кодируется в little-endian. Входящее логическое применение подавляет локальный
  raw-захват для затронутой транзакции. Это пока явный путь применения engine;
  транспортный контур pull/push остаётся только для raw DBI.
   `DirectSyncPeer` используется для синхронизации в одном процессе в тестах и примерах,
   `HttpSyncPeer` задаёт HTTP-образный стык адаптера, `WebSocketSyncPeer` задаёт
   стык двоичных сообщений, а `SyncWorker` запускает фоновый polling.
   `mdbx_containers/sync/transport.hpp` — агрегирующий заголовок транспортного слоя.
   Подключаемые готовые заголовки привязок Simple-Web HTTP/WebSocket находятся в
  `mdbx_containers/sync/transports/simple_web/`, а опциональный Kurlyk/libcurl
   привязка HTTP-клиента находится в `mdbx_containers/sync/transports/kurlyk/`.
  `MDBXC_SIMPLE_WEB_HTTP_TRANSPORT`,
  `MDBXC_SIMPLE_WEB_WEBSOCKET_TRANSPORT` и `MDBXC_KURLYK_HTTP_TRANSPORT`
   включают эти цели зависимостей. Цели конкретных backend'ов задают
  `MDBXC_HAS_SIMPLE_WEB_HTTP_TRANSPORT`,
  `MDBXC_HAS_SIMPLE_WEB_WEBSOCKET_TRANSPORT` или
   `MDBXC_HAS_KURLYK_HTTP_TRANSPORT` для условного подключения заголовков backend'ов.
   Установленный пакет также экспортирует CMake-функции provider для этих
   готовых транспортных целей.
  Начните с [карты архитектуры sync](guides/sync-architecture-RU.md), затем с
  [обзора sync](docs/sync-RU.md), используйте [руководство по сценариям
  sync](docs/sync-use-cases-RU.md) для выбора поддерживаемой модели данных и
   [руководство по
   схемам развёртывания](docs/sync-deployment-patterns-RU.md) для выбора
   модели данных с несколькими origin, [руководство по логической и упорядоченной
   синхронизации](docs/sync-logical-RU.md) либо [руководство по восстановлению и полным снимкам](docs/sync-recovery-RU.md)
  для этих путей.
   См. [заметки о промышленном транспорте sync](guides/sync-transport-production.md)
   про TLS/WSS, ротацию токенов, согласованную остановку, структурированное
   журналирование и автономную сборку зависимостей. См.
   [матрицу покрытия таблиц sync](guides/sync-table-coverage.md) про текущий
   статус поддержки обёрток и
   [чек-лист готовности sync v0.1](guides/sync-v0.1-readiness.md) про
  готовность релиза и отложенные задачи.
   Примеры с сокетами используют эти привязки вместо повторной реализации
   транспорта в каждом файле. Сетевой формат для специализированных таблиц отложен.
   HTTP-аутентификация,
   проверки удалённого адреса и заголовки ограничения частоты живут в локальном
   контексте policy адаптера, а не внутри DTO sync;
  см. `include/mdbx_containers/sync/DESIGN.md`.

### 🗄️ Структура и конфигурация
- Несколько логических таблиц внутри одного MDBX-файла.
- Гибкая конфигурация: `read_only`, `writemap_mode`, `readahead`, `no_subdir`,
  `sync_durable`, `max_readers`, `max_dbs`, `relative_to_exe`.
- В режиме `read_only` wrapper'ы таблиц открывают существующие DBI через
  read-only транзакцию и игнорируют `MDBX_CREATE`; записи всё равно падают через MDBX.
- Подробнее см. `docs/configuration.dox`.

### 🧰 Совместимость
- Header-only использование.
- Единственная сторонняя зависимость ядра — [libmdbx](https://github.com/erthink/libmdbx).
- Требует C++11 или новее.
- **Windows (MSVC)** пока не поддерживается. Используйте MinGW-w64 (GCC) или
  Clang под Windows.

## 🛠️ Установка

1. Скопируйте каталог `include/` в свой проект или подключите репозиторий как
   submodule.
2. Убедитесь, что `libmdbx` доступна вашей системе сборки. Установите
   `MDBXC_DEPS_MODE=BUNDLED`, чтобы использовать bundled submodule в
   `external/libmdbx`, или `SYSTEM`/`AUTO` для установленного пакета. Если
   проект подключён как subproject, уже существующий parent target
   `mdbx::mdbx`, `mdbx::mdbx-static`, `libmdbx::mdbx` или
   `libmdbx::mdbx-static` переиспользуется до поиска пакета, submodule или
   FetchContent. Parent targets имеют приоритет над `MDBXC_DEPS_MODE`, включая
   `BUNDLED`.
3. Используйте компилятор с поддержкой C++11 или новее.

При ручной сборке под Windows для открытия соединения нужно подключить
системную библиотеку `bcrypt` даже с выключенным Sync: она нужна для
инициализации каталога. CMake-цель подключает её автоматически; см.
[сборку и тестирование](guides/build-and-test.md#cmake-options).

### Сборка через CMake

```bash
cmake -S . -B build \
    -DMDBXC_DEPS_MODE=BUNDLED \
    -DMDBXC_BUILD_TESTS=ON \
    -DMDBXC_BUILD_EXAMPLES=ON \
    -DMDBXC_USE_ASAN=ON \
    -DCMAKE_CXX_STANDARD=17
cmake --build build
ctest --test-dir build --output-on-failure
```

> **Предупреждение**
> Собирайте все translation unit'ы, использующие mdbx-containers, с одинаковым
> стандартом C++, настройками выравнивания/упаковки структур и набором feature
> macros. Смешивание C++11 и C++17 сборок или изменение ABI-чувствительных
> define'ов между файлами может привести к ODR-нарушениям и неопределённому
> поведению.

Пользователи Windows могут запускать `.bat`-скрипты, например
`build-mingw-17-examples.bat`, `build-mingw-17-tests.bat` или
`build-mingw-11-tests.bat`.

## 🧪 Примеры использования

**Откройте окружение один раз, а транзакцию начинайте на время операции.**
В сервисе открывайте окружение и таблицы вне обработчиков запросов. Храните
один общий `Connection` на окружение и используйте таблицы повторно, обычно
по экземпляру на рабочий поток. Если передавать `Config`, каждая таблица
попытается открыть новое соединение. Обычный конструктор таблицы сам начинает
транзакцию, поэтому вызывайте его **до** начала транзакции чтения или записи.

Для атомарной записи или согласованного снимка передайте всем участвующим
таблицам одну RAII-транзакцию. См. [пример](examples/single_transaction_demo.cpp)
и [руководство](guides/table-api-guide.md#storage-lifetime).

### Проверяемое хранилище (экспериментально)

Для одной уже созданной карты сначала проверьте формат. Пример требует
инициализированное хранилище. Даже с настройками по умолчанию этот вызов
не создаёт файл или недостающую карту и не повторяет попытку без проверки.

```cpp
#include <mdbx_containers/KeyValueTable.hpp>

using Orders = mdbxc::KeyValueTable<std::int32_t, std::uint32_t>;

int main() {
    mdbxc::Config config;
    config.pathname = "orders.mdbx";
    config.read_only = true;
    auto orders = Orders::open_checked_existing(config, "orders");
    return orders.contains(42) ? 0 : 1;
}
```

Запустите [checked_map_attach](examples/checked_map_attach.cpp) с аргументами
`init orders.mdbx` на новом пути, затем `read orders.mdbx` для повторного чтения.
Для нескольких карт откройте одно соединение Checked, вызовите `open_existing`
для всех нужных имён в одной транзакции чтения и проверьте метаданные приложения.
Совпадение физического формата не подтверждает принадлежность схемы.

| Состояние | Подключение Checked для чтения или записи | Явная инициализация с записью |
| --- | --- | --- |
| Нет пути или пустое окружение без метки | Отказ | Только при явном создании нового хранилища |
| Есть совместимая метка | Только существующие карты | Отказ |
| Есть только каталог MXCT | Прикладных карт нет | Продолжать через Checked и `create_only` лишь при независимом подтверждении прерванной инициализации |
| Есть часть прикладной схемы | Не принимать неполный набор, не достраивать недостающие карты | Отказ |
| Непустая база без метки, повреждение или несовместимый формат | Отказ, разбор на отдельной копии | Отказ |

Инициализация недоступна в режиме чтения. Создавайте всю прикладную
схему в одной транзакции записи. Вызов для одной карты проверяет **только
указанную карту**, а не полноту прикладной схемы, и отвергает `InitializeEmpty`.

Режим по умолчанию `StorageMode::Unchecked` **не** гарантирует безопасное
обновление базы без меток. Не переходите на него после отказа проверки.
Для новой пустой базы один раз задайте `config.storage_mode = mdbxc::StorageMode::InitializeEmpty;`.
При повторном открытии, включая чтение, используйте `mdbxc::StorageMode::Checked`.
На открытом соединении `connect(config)` игнорирует другие настройки, но при
запросе иного режима хранения возвращает ошибку `MDBX_INCOMPATIBLE`. После
инициализации действует `Checked`. Для смены политики нужно новое соединение.
Этот эксклюзивный режим поддерживает часть таблиц `KeyValueTable` и
`ValueTable` и резервирует одну дополнительную DBI. Sync и другие семейства
недоступны. Таблица одного значения **не** равнозначна карте, даже если
у обеих ключ типа `uint32_t`. Используйте `ValueTable::create_only` в той же
транзакции записи, что и для карт, и `ValueTable::open_existing` в их общей
транзакции чтения. Поддерживаемые байтовые векторы и строки имеют одинаковое
представление. Для своего формата заранее преобразуйте данные в байты и
задайте в карте `EncodedMapOptions` идентификатор и ревизию кодека. Нельзя
определять его по размеру структуры или флагам DBI.
`inspect_checked_inventory(txn)` отделяет зарегистрированные карты (в том
числе пустые) от служебных именованных DBI в снимке. Метод не перечисляет таблицы,
не определяет владельца прикладной схемы и отказывает в режиме Unchecked.
`catalog_entries` по-прежнему считает физические записи MainDB, а
`named_table_count(txn)` — все именованные DBI. Ни одно значение не показывает
число свободных слотов. Само открытие не разрешает создание или ремонт схемы.
В `Config::max_dbs` зарезервируйте одну именованную DBI под MXCT.
После открытия файла проверяйте фактические `page_size` и `max_key_bytes`
через `inspect_environment(txn)`, а не по запрошенным настройкам.
Различайте явное создание на новой базе, подключение к проверенной полной
схеме и явное продолжение известной прерванной инициализации без
пользовательских карт. Проверяйте имена и профиль в управляемой транзакции.
Не восстанавливайте частичную схему автоматически.
См. [пример настройки](guides/table-api-guide.md#checked-map-setup).

### Базовая key-value таблица

В следующем примере используется прежний режим Unchecked. Запускайте его
на отдельной временной базе, а не на хранилище неизвестного происхождения.

```cpp
#include <mdbx_containers/KeyValueTable.hpp>
#include <iostream>
#include <map>

int main() {
    mdbxc::Config config;
    config.pathname = "example.mdbx";
    config.max_dbs = 4;

    auto conn = mdbxc::Connection::create(config);
    mdbxc::KeyValueTable<int, std::string> table(conn, "my_map");

    table.insert_or_assign(1, "Hello");
    table.insert_or_assign(2, "World");

    std::map<int, std::string> result;
    table.load(result);

    for (const auto& pair : result)
        std::cout << pair.first << ": " << pair.second << "\n";

    return 0;
}
```

В `KeyValueTable` и обеих раскладках `HashedKeyValueStore` преобразование
`table[key]` в значение читает существующую строку без открытия пишущей
транзакции. После промаха ключ повторно проверяется в пишущей транзакции:
если другой поток уже вставил строку, возвращается его значение, иначе
вставляется значение по умолчанию. Активная транзакция переиспользуется;
читающая не может создать строку. Присваивание по-прежнему заменяет
значение. Для поиска без изменений используйте `find`.

### Сканирование диапазонов

`range()` использует тот же стиль контейнеров, что `retrieve_all()` и
`operator()()`: `KeyTable` по умолчанию возвращает `std::set`, `KeyValueTable`
возвращает `std::map`, а `KeyMultiValueTable` возвращает `std::multimap`.
Для упорядоченного результата в `KeyTable` и `KeyValueTable` используйте
`range<std::vector>()`; для всех физических пар `KeyMultiValueTable` используйте
`range_vector()`. `range_values()` по умолчанию возвращает `std::vector`, но
может заполнять и другие контейнеры, например `std::set`.

```cpp
auto by_key = table.range(10, 20);
auto ordered_pairs = table.range<std::vector>(10, 20);
auto unique_values = table.range_values<std::set>(10, 20);
```

Упорядоченные key-based таблицы также предоставляют `for_each_range()` для потокового обхода,
`filter_range()` как тонкий collecting-helper, `lower_bound()`/`upper_bound()`,
`first()`/`last()`, `min_key()`/`max_key()`, `range_reverse()`,
`contains_range()`, `count_range()` и `erase_range()`.

### Embedded vector store

`VectorStore` сохраняет embeddings, text и metadata в MDBX-таблицах и
пересобирает точный RAM-индекс при открытии. Это MVP для локального RAG: поиск
точный `O(N * dim)`, все embeddings загружаются в RAM, а ANN/HNSW,
metadata filtering и генерация embeddings не входят в область MVP.

Имена коллекций валидируются, а не переписываются: используйте непустые имена
только из ASCII-букв, цифр, `_` и `-`.

Сейчас sync воспроизводит четыре внутренних DBI этого store как raw physical
изменения. На всех репликах используйте одно имя коллекции и совместимый кодек
embedding. Метрика вектора является локальной конфигурацией запроса; если
ранжирование поиска должно совпадать, настройте одинаковую метрику на каждой
реплике. У коллекции должен быть один назначенный пишущий узел либо приложение
должно внешне сериализовать все пишущие узлы: локальный `add()` выделяет id из
локального состояния и не даёт межузловой идентичности
allocation или conflict resolution. Opt-in `VectorStoreLogicalAdapter`
использует явные id и атомарно применяет add, erase и clear по всем четырём DBI.
При erase id marker сохраняется как allocation high-water, а clear сбрасывает
все четыре DBI. Incoming logical add проверяет dimension embedding до mutation.
Это application-owned logical recipe, а не distributed allocator или
автоматический transport path.

```cpp
#include <mdbx_containers/vector.hpp>
#include <iostream>

mdbxc::Config cfg;
cfg.pathname = "rag.mdbx";
cfg.max_dbs = 8;

mdbxc::VectorStore store(cfg, "docs");

mdbxc::Embedding e1;
e1.dim = 3;
e1.values = {1.0f, 0.0f, 0.0f};

uint64_t id = store.add(e1, "Hello world", "{\"source\":\"test\"}");

mdbxc::Embedding query;
query.dim = 3;
query.values = {1.0f, 0.1f, 0.0f};

auto results = store.search(query, 5);
for (const auto& r : results) {
    std::cout << r.id << " " << r.score << " " << r.text << "\n";
}
```

### Descriptor-driven vector collection

`VectorCollection` -- отдельная persistent-основа для vector backend, которым
нужны стабильные record id, принадлежащие приложению. Descriptor сохраняется
при первом открытии и при каждом последующем открытии должен точно совпадать
до открытия или изменения vector records. Он включает dimension, metric,
normalization, версии vector codec, signature encoder и block layout. Record id
-- непустые непрозрачные последовательности байтов `std::string`, включая
встроенные NUL-байты.
Версия 1 хранит только vector codec `raw-f32`/`1`, signature encoder `none`/`1`
и block layout version `1`. `normalization` фиксирует provenance pipeline и не
преобразует сохранённые значения.

Сейчас collection предоставляет только durable insert-or-replace, read, erase
и count. В нём пока нет RAM index, exact-search API, ANN backend или
logical-sync adapter. `VectorStore` остаётся неизменным supported embedded
exact-search MVP.

```cpp
mdbxc::VectorCollectionDescriptor descriptor;
descriptor.collection_id = "knowledge-v1";
descriptor.dimension = 3;
descriptor.metric = mdbxc::VectorMetric::COSINE;
descriptor.normalization = mdbxc::VectorNormalization::None;
descriptor.vector_codec_id = "raw-f32";
descriptor.vector_codec_version = 1;
descriptor.signature_encoder_id = "none";
descriptor.signature_encoder_version = 1;
descriptor.block_layout_version = 1;

mdbxc::VectorCollection collection(cfg, descriptor);
collection.insert_or_assign("document:42", e1);
```

### Hash-indexed key-value store

```cpp
#include <mdbx_containers/HashedKeyValueStore.hpp>

// Layout LargeValues использует два DBI: hash-index и таблицу записей.
mdbxc::Config config;
config.pathname = "hashed.mdbx";
config.max_dbs = 4;

auto conn = mdbxc::Connection::create(config);
mdbxc::HashedKeyValueStore<std::string, std::string> cache(conn, "cache");

cache.insert_or_assign("url:https://example.test", "queued");
std::string state = cache.at("url:https://example.test");
```

В `SmallValues` дубликат содержит 8 байт длины ключа, сам ключ и
сериализованное значение. В `LargeValues` новой записи индекса нужно 8 байт
на порядковый номер. В обоих случаях действует положительный лимит
`Config::max_dupsort_value_size`; ограничения MDBX действуют даже при
отключённом лимите. Размер проверяется до первого изменения каждой строки.
Если вызов хеш-таблицы завершился ошибкой **после** внесения изменений
(включая предыдущие строки в `append` или `reconcile`), зафиксировать
транзакцию уже нельзя. Перед повтором откатите переданную транзакцию целиком.
Автоматическая транзакция при ошибке откатывается сама.

### Таблица только для ключей

```cpp
#include <mdbx_containers/KeyTable.hpp>
#include <set>

mdbxc::KeyTable<std::string> keys(conn, "tags");
keys.insert("active");
keys.insert("archived");

std::set<std::string> restored = keys.retrieve_all();
```

### Таблица одного значения

```cpp
#include <mdbx_containers/ValueTable.hpp>

struct AppState {
    int schema_version = 1;
    int active_profiles = 0;

    std::vector<uint8_t> to_bytes() const;
    static AppState from_bytes(const void* data, size_t size);
};

mdbxc::ValueTable<AppState> state(conn, "app_state");
state.set(AppState{});

AppState loaded = state.get_or(AppState{});
```

### Таблица с несколькими значениями на ключ

```cpp
#include <mdbx_containers/KeyMultiValueTable.hpp>

mdbxc::KeyMultiValueTable<int, std::string> events(conn, "events");
events.insert(7, "created");
events.insert(7, "created"); // одинаковые повторы сохраняются
events.insert(7, "sent");

std::vector<std::string> values = events.find(7);
```

### Упорядоченная таблица с несколькими значениями на ключ

```cpp
#include <mdbx_containers/KeyOrderedMultiValueTable.hpp>

mdbxc::KeyOrderedMultiValueTable<int, std::string> timeline(conn, "timeline");
timeline.append(7, "created");
timeline.append(7, "created"); // одинаковые повторы сохраняются
timeline.append(7, "sent");

std::vector<std::string> ordered_values = timeline.find(7);
```

### Одна RAII-транзакция для нескольких таблиц

```cpp
mdbxc::Config config;
config.pathname = "txn.mdbx";
auto conn = mdbxc::Connection::create(config);
mdbxc::KeyValueTable<int, std::string> table(conn, "demo");
mdbxc::ValueTable<int> schema(conn, "schema");

auto txn = conn->transaction(mdbxc::TransactionMode::WRITABLE);
table.insert_or_assign(10, "ten", txn);
schema.set(1, txn);
txn.commit();
```

Передавайте сам объект транзакции, а не `txn.handle()`. Обычные методы таблиц
с `const Transaction&` требуют активной транзакции этого соединения и потока,
а для изменений — права записи. Если транзакция не подходит, они выбрасывают
`std::invalid_argument`, не выбирая другую транзакцию. Для чтения с бюджетом
возвращается `ReadStatus::InvalidTransaction`. Успешный `begin()` после
фиксации или отката создаёт новую активацию и не восстанавливает ранее
заимствованные данные.

### Закрытие connection

Используйте `disconnect()`, когда lifecycle уже чистый: все транзакции и курсоры
закрыты.

```cpp
{
    mdbxc::KeyValueTable<int, std::string> table(conn, "items");
    table.insert_or_assign(1, "done");
}
conn->disconnect();
```

Используйте `shutdown()`, когда worker-потоки ещё могут завершать текущую
транзакцию. Метод запрещает новые транзакции, ждёт закрытия transaction handles
и затем отключает environment.

```cpp
stop_requested.store(true);
conn->shutdown();
worker.join();
```

Используйте `shutdown_for(timeout)`, когда остановка сервиса должна иметь
ограниченное время ожидания.

```cpp
if (!conn->shutdown_for(std::chrono::seconds(2))) {
    request_worker_stop();
    worker.join();
    conn->shutdown();
}
```

Полный runnable пример находится в `examples/connection_shutdown_example.cpp`.

### Сериализация пользовательской структуры

```cpp
struct MyData {
    int id;
    double value;

    std::vector<uint8_t> to_bytes() const {
        std::vector<uint8_t> bytes(sizeof(MyData));
        std::memcpy(bytes.data(), this, sizeof(MyData));
        return bytes;
    }

    static MyData from_bytes(const void* data, size_t size) {
        MyData out{};
        std::memcpy(&out, data, sizeof(MyData));
        return out;
    }
};

mdbxc::KeyValueTable<int, MyData> table(conn, "my_data");
table.insert_or_assign(42, MyData{42, 3.14});
```

## 📚 Документация

- Больше примеров см. в каталоге `examples/`. Примеры топологий sync кратко
  описаны в `examples/README-sync-RU.md`.
- Команды benchmark-а sync и описание CSV находятся в `benchmarks/README-sync-RU.md`.
- Информация об API и архитектуре находится в Doxygen-страницах `docs/*.dox`.
- Документацию можно сгенерировать через Doxygen; сгенерированные
  `docs/html/` и `docs/latex/` нельзя редактировать вручную.

## 📄 Лицензия

Проект распространяется под лицензией MIT.

Проект может использовать bundled [libmdbx](https://github.com/erthink/libmdbx)
из `external/libmdbx`, распространяемую под Apache License 2.0. Подробнее см.
`docs/libmdbx.LICENSE`.
