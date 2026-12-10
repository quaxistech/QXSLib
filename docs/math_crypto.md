# Точная арифметика, статистика, криптография и кодирование

## 1. Границы ответственности

Этап 10 добавляет пять независимых статических библиотек. Ни один новый
компонент не изменяет существующий DB, JSON, HTTP, WebSocket, Server или Log.

| Target | Заголовок | Зависимости |
|---|---|---|
| `QXS::decimal` | `<qxs/decimal.hpp>` | Core, Boost.Multiprecision headers >= 1.83 |
| `QXS::money` | `<qxs/money.hpp>` | Decimal |
| `QXS::math` | `<qxs/math.hpp>` | Core, стандартный C++23 |
| `QXS::crypto` | `<qxs/crypto.hpp>` | Core, OpenSSL Crypto >= 3.0 |
| `QXS::encoding` | `<qxs/encoding.hpp>` | Core, стандартный C++23 |

Точная арифметика для учёта средств отделена от статистики. Crypto
обрабатывает непрозрачные байты, Encoding — их представление. Биржевой
адаптер отвечает за формирование prehash, порядок параметров, timestamp,
выбор алгоритма и формат подписи по документации конкретного API.

Нет зависимости Crypto от Encoding: приложение может использовать любую
форму представления. Нет зависимости Money от JSON/DB: приложение выбирает
параметры SQL/JSON string в соответствии со своим точным schema contract.

### Подключение CMake

```cmake
set(QXSLIB_BUILD_TESTS OFF)
set(QXSLIB_BUILD_DECIMAL ON)
set(QXSLIB_BUILD_MONEY ON)
set(QXSLIB_BUILD_MATH ON)
set(QXSLIB_BUILD_CRYPTO ON)
set(QXSLIB_BUILD_ENCODING ON)
add_subdirectory(path/to/QXSLib)
target_link_libraries(application PRIVATE
    QXS::money QXS::math QXS::crypto QXS::encoding)
```

При `add_subdirectory` дополнительные модули по умолчанию выключены.
При самостоятельной сборке все включены. `MONEY=ON` с `DECIMAL=OFF`
является ошибкой конфигурации, не неявной сменой параметров проекта.
`QXS::money` уже публично предоставляет Decimal. Boost/OpenSSL types не
попадают в публичные заголовки новых targets.

## 2. Контракт Decimal

### 2.1. Представление

Число имеет вид `sign * coefficient * 10^(-scale)`.

- Модуль coefficient хранится в двух 64-битных limbs, предел `10^38-1`.
- Scale: 0..38. Это переменный scale, не всегда 18 или 8.
- Максимум значащих цифр коэффициента: 38 после нормализации.
- Минимальное положительное значение: `0.00000000000000000000000000000000000001`.
- Максимальное целое: `99999999999999999999999999999999999999`.
- Единственный ноль, без отрицательного нуля.
- `1`, `1.0`, `+0001.000` равны и имеют одинаковое представление.

Например, `123.45` — coefficient=12345, scale=2. Поле scale не обозначает
обязательное количество знаков для API; канонизация убирает конечные нули.
Для биржи, требующей ровно восемь дробных знаков, нужен `format_fixed(8)`.
Двоичное внутреннее представление не является wire/storage format. Не
записывать raw struct в БД, сеть или файл: padding/ABI не являются контрактом.

Обычный `double` не способен точно представить большинство десятичных
дробей. Decimal намеренно не имеет конструктора из `float`, `double` или
неявного преобразования из строки. Используй `parse()` или `from_scaled()`.

### 2.2. Разбор и форматирование

`Decimal::parse(text)` возвращает `Result<Decimal>`.

Строгая ASCII-грамматика: `[+-]?[0-9]+(\.[0-9]+)?`.
Максимум 128 входных байтов. Разрешены leading zeros и нормализуемые
trailing zeros. Запрещены пробелы, разделители групп, запятая, Unicode-цифры,
экспонента, `.1`, `1.`, `NaN`, `Inf`, embedded NUL. Значение за пределами
представления не округляется автоматически.

`to_string()` — точный канонический текст, без экспоненты и locale.
`format_fixed(scale)` добавляет конечные нули до указанного scale, не
округляет. Например, `parse("1.2300")->format_fixed(4)` даёт `1.2300`,
а `format_fixed(1)` возвращает `inexact`. Чтобы округлить, сначала
`quantize(value,1,mode)`. Форматирование может законно выдать больше
38 символов: добавленные справа нули не повышают математическую точность.

### 2.3. Целочисленные ticks

```cpp
#include <qxs/decimal.hpp>

qxs::Result<std::int64_t> to_ticks(std::string_view text)
{
    auto amount=qxs::decimal::Decimal::parse(text);
    if (!amount) return std::unexpected(amount.error());
    // В данном приложении 1 USD = 10^10 ticks.
    return amount->to_scaled(10, qxs::decimal::Rounding::exact);
}
```

`to_scaled(scale,mode)` получает coefficient при фиксированном scale и
проверяет диапазон int64_t. `from_scaled(coefficient,scale)` — обратное
преобразование. Оба поддерживают INT64_MIN без попытки вычислить `-INT64_MIN`
в знаковом 64-битном целом. В приведённом примере 20 USD → 200000000000
целых ticks. Правило 10^10 принадлежит приложению, не библиотеке.

Не использовать `double` как промежуточный тип. Для PostgreSQL NUMERIC,
возвращаемого текстом DB Driver, вызывать Decimal::parse. Для SQLite
хранить фиксированные суммы в INTEGER при допустимом диапазоне либо
канонический текст; SQLite REAL не является точным денежным хранилищем.
Для SQLite TEXT не использовать обычное лексикографическое сравнение
как числовое, например `"10" < "2"`.

### 2.4. Операции и промежуточные значения

| Функция | Семантика |
|---|---|
| `add(a,b)`, `subtract(a,b)` | Точное сложение/вычитание с выравниванием scale |
| `multiply(a,b)` | Точное произведение, иначе overflow |
| `multiply(a,b,scale,mode)` | Произведение, одно округление до scale |
| `divide(a,b,scale,mode)` | Рациональное деление, одно округление до scale |
| `quantize(a,scale,mode)` | Округление десятичного scale |
| `quantize_step(a,step,mode)` | Округление к кратному положительного step |
| `is_multiple(a,step)` | Точная проверка кратности положительного step |
| `sum(span)` | Точная сумма с широким аккумулятором, до 1 000 000 элементов |
| `mean(span,scale,mode)` | Среднее, одно округление, пустой вход запрещён |
| `negated()`, `abs()` | Изменение знака без переполнения |

При выравнивании scale или произведении 128-bit representation недостаточно.
Поэтому внутри implementation используется проверяемый fixed-size integer
Boost.Multiprecision `cpp_int_backend<512,512,signed_magnitude,checked,void>`.
Это не floating point. Выделение heap для самого промежуточного integer
не требуется. checked запрещает modulo wrap. Максимум промежуточного
числителя деления — менее `10^114`; максимум parse — менее `10^128`;
накопитель суммы при максимальном count — менее `10^82`. Всё помещается
в 512 bits. Нормализация выполняется до проверки окончательной ёмкости.

Пример: большое значение и его отрицание могут законно сократиться,
поэтому sum не вызывает `add()` с сужением после каждой итерации.
Также rounded multiply сначала вычисляет широкое точное произведение,
затем округляет, а не округляет каждый operand отдельно.

Не допускаем неявный `operator+`, `operator*` или `operator/`, поскольку
они скрыли бы Result или вынудили бы бросать исключение при ожидаемом
переполнении. Сравнение (`==`, `<=>`) допустимо: не теряет точность.

### 2.5. Правила округления

Математическое округление деления выполняется на модуле целого частного
и остатка; знак восстанавливается после выбора величины. При отрицательных
числах floor и toward_zero различаются. Режим выбирается явно.

| Режим | +1.25, scale=1 | -1.25, scale=1 |
|---|---:|---:|
| `exact` | ошибка | ошибка |
| `toward_zero` | 1.2 | -1.2 |
| `away_from_zero` | 1.3 | -1.3 |
| `floor` | 1.2 | -1.3 |
| `ceil` | 1.3 | -1.2 |
| `half_away` | 1.3 | -1.3 |
| `half_even` | 1.2 | -1.2 |

`half_even` при 1.35 → 1.4, поскольку чётный coefficient 14.
При `exact` допускается только нулевой remainder. Даже `1/3` при 38
дробных знаках не является точным результатом; нужен явный режим округления.
Если после округления результат выходит за пределы Decimal — overflow.
Утрата слишком малого числа при явном округлении к нулю допустима;
при точном умножении `10^-38 * 10^-38` возвращается overflow.

### 2.6. Tick и lot

Число с двумя десятичными знаками не обязательно кратно 0.05.

- `quantize_step(1.024,0.05,half_even)` → 1.00 (канонически 1).
- `quantize_step(-1.01,0.05,floor)` → -1.05.
- `quantize_step(0.0019,0.00025,floor)` → 0.00175.

`step` должен быть строго положительным. Никаких epsilon-проверок.
Приложение выбирает step и направление округления из актуальных правил
инструмента. QXSLib не решает, округлять ли цену покупки вниз или вверх,
и не знает минимальный notional, balance или биржевые лимиты.

### 2.7. Ошибки

`qxs.decimal`: `invalid_format`, `overflow`, `inexact`, `division_by_zero`.
Неверный scale/режим/step возвращает std::errc::invalid_argument.
Decimal — value type, доступен для конкурентного чтения; нельзя параллельно
изменять один C++ объект без синхронизации. Нет глобального изменяемого
арифметического контекста и режима округления.

## 3. Money и Price

`qxs::money::Asset` — явно назначенный идентификатор актива (1..64 ASCII
байта, первый alnum, остальные alnum или `:._-`). Case-sensitive, нет
автоматического uppercase, conversion или ISO registry. `USDT:ETH` и
`USDT:TRON` различаются, если так определено в каталоге приложения.

`Money(Asset, Decimal)` представляет знаковую сумму. Отрицательные
значения корректны для PnL и обязательств. `add`, `subtract`, `compare`
требуют совпадения Asset. При различии — `asset_mismatch`; это техническая
защита от случайного смешения единиц, а не конвертация.

`Price::create(base,quote,value)` требует разных активов и положительную
цену. Направление: **quote units per one base unit**.

```cpp
#include <qxs/money.hpp>

qxs::Result<qxs::money::Money> example()
{
    using namespace qxs::money;
    auto btc=Asset::parse("BTC"), usdt=Asset::parse("USDT");
    auto quantity=Decimal::parse("0.00015");
    auto unit_price=Decimal::parse("60000.05");
    if (!btc) return std::unexpected(btc.error());
    if (!usdt) return std::unexpected(usdt.error());
    if (!quantity) return std::unexpected(quantity.error());
    if (!unit_price) return std::unexpected(unit_price.error());
    auto price=Price::create(*btc,*usdt,*unit_price);
    if (!price) return std::unexpected(price.error());
    auto notional=price->to_quote(Money(*btc,*quantity),8,Rounding::exact);
    if (!notional) return std::unexpected(notional.error());
    // 10 bps = 0.001 = 0.1%. Это иллюстрация арифметики, не тариф биржи.
    return fee(*notional,rate_from_bps(10),8,Rounding::ceil);
}
```

Точное значение notional: 9.0000075 USDT. Комиссия при указанном
округлении вверх: 0.00900001 USDT. Для quote→base вызывается `to_base`,
который делит, а не умножает. `scale`, `quantize`, `quantize_step` сохраняют
asset. `fee` требует неотрицательного notional и rate. Rebates — отдельные
знаковые суммы, не смешиваем их с политикой fee. `rate_from_bps` принимает
int64_t и возвращает точную долю bps/10000.

Ошибки Money: `asset_mismatch`, `invalid_asset`, `invalid_price`, плюс
исходные ошибки Decimal. Правила precision по инструменту, PnL, rebates,
доступный баланс, налоговые и торговые расчёты принадлежат приложениям.

## 4. Checked arithmetic и Statistics

### 4.1. Проверяемые целые

`qxs::math::Integer` — concept для стандартных знаковых/беззнаковых целых,
кроме bool и символьных типов; signed/unsigned char используются как int8.

- `checked_add`, `checked_subtract`, `checked_multiply`.
- `checked_divide`, `checked_remainder`, `checked_abs`.
- `checked_cast<To>`, `checked_power(base,uint32 exponent)`.

Проверки выполняются до операции, чтобы не было signed overflow/UB.
Unsigned wrap также запрещён. Деление на ноль — argument_out_of_domain;
выход за пределы — value_too_large. Минимальное знаковое значение / -1
и соответствующий remainder отклоняются. `checked_power(0,0)` определён
как 1 (пустое произведение), вычисляется за O(log exponent).

В C++23 нет стандартных операторов, автоматически сообщающих об overflow.
Для narrowing используется std::in_range из C++20. Для остальных операций
проверяются границы numeric_limits. Реализация не зависит от расширений
`__int128` или конкретных compiler intrinsics; тесты GCC/Clang используют
intrinsics как независимый reference для широких целых.

### 4.2. Moments

`Moments` хранит count, mean, M2, min и max; один объект можно обновлять
потоково, не сохраняя весь ряд. `add(x)` использует Welford:

```
n_new = n + 1
delta = x - mean
mean_new = mean + delta / n_new
M2_new = M2 + delta * (x - mean_new)
```

Это численно устойчивее прямого вычисления `mean(x*x) - mean(x)^2`,
которое теряет значащие цифры для больших смещённых данных.
`variance(population)` = M2/n; `variance(sample)` = M2/(n-1).
Для пустой выборки variance не определена; для sample требуется n>=2.
`mean`, `minimum`, `maximum` возвращают optional: пустой набор не ноль.
`stddev` вычисляет sqrt(variance).

`merge` использует Chan parallel merge; объединение независимых частей
позволяет собирать статистику в worker threads, затем агрегировать её.
`merge(*this)` допустим и удваивает набор. Предел count 10^12.
Ошибочный add/merge не изменяет прежние данные.

### 4.3. Covariance и OLS

`Covariance::add(x,y)` поддерживает парные наблюдения и центральные
суммы xx, yy, xy. `merge` объединяет независимые накопители.

- `covariance(population/sample)` — центральная сумма xy / n либо n-1.
- `correlation()` — Pearson rho; требует обе ненулевые дисперсии.
- `slope()` — коэффициент OLS регрессии y на x, xy/xx.
- `intercept()` — mean_y - slope*mean_x.

Константный x, недостаток данных, NaN, Inf и непредставимый результат
не скрываются под нулём. Незначительный выход rho за [-1,1] из-за
численного округления ограничивается диапазоном; существенный — ошибка.
Накопители не интерпретируют correlation как причинность.

### 4.4. EMA и rolling window

`Ema::create(alpha)`, 0 < alpha <= 1, либо `from_period(period)` с
alpha=2/(period+1). Первая EMA равна первому sample, без искусственного
начального нуля. Параметр period не заменяет time-weighted sampling при
неравномерных timestamps.

`RollingMoments::create(capacity)` требует 1..1 000 000. Фиксированный
ring buffer выделяется при create. `add` O(1), `snapshot` O(N) вычисляет
Welford по текущему окну в хронологическом порядке. Это осознанный выбор
для устойчивости, а не O(1) rolling-removal алгоритм, накапливающий drift.
После move источник непригоден для add/snapshot. Ошибка snapshot при
переполнении не изменяет ring; приложение может добавить следующее значение.

Statistics использует long double и является **приближённой** математикой.
Результаты зависят от ABI, rounding и порядка samples. Не использовать
для ledger, точного финансового учёта и сравнения денежных порогов.
Не включать `-ffast-math`: проверки NaN/Inf и IEEE-семантика важны.
Один владелец accumulator либо внешняя синхронизация; скрытых mutex нет.

## 5. Crypto: контракты и безопасность

OpenSSL EVP используется для всех криптографических алгоритмов. Не
загружаем legacy provider и не изменяем глобальную конфигурацию OpenSSL.
Провайдер выбирается текущей доверенной конфигурацией процесса. Если
алгоритм недоступен, возвращается ошибка, не fallback на слабый алгоритм.
Не заявляем FIPS validation: наличие OpenSSL не означает сертифицированный
FIPS deployment. Ошибки не содержат key/PEM/passphrase/message. Публичные
вызовы очищают thread-local OpenSSL error queue при входе/выходе; сторонний
код должен извлечь собственные ошибки перед вызовом Crypto.

`ByteView = std::span<const std::byte>` — невладеющий диапазон. Не
копирует содержимое, не ищет NUL. Caller сохраняет память в течение вызова.
`Bytes = std::vector<std::byte>` владеет данными. Для текстового сообщения:

```cpp
std::string_view text="exact bytes";
auto message=std::as_bytes(std::span(text.data(),text.size()));
```

При embedded NUL передавать явную длину string_view; не преобразовывать
бинарные данные в C-string. Все криптографические функции оперируют точными
байтами и не выполняют trim, JSON canonicalization или locale conversion.

### 5.1. Хеширование

| Digest | Размер результата |
|---|---:|
| `sha256` | 32 bytes |
| `sha512` | 64 bytes |
| `sha3_256` | 32 bytes |

`hash(Digest,ByteView)` — one-shot. `Hash::create` / `update` / `finish`
— инкрементальная обработка. Например, файловый хеш вычисляется небольшими
чанками без чтения целого файла в RAM. Max chunk/one-shot 16 MiB,
max stream 1 TiB. `finish` однократен. Provider error при update
инвалидирует контекст, ошибка лимита до update его не меняет.
Хеширование не является шифрованием или MAC. SHA3-256 не равен Ethereum
Keccak-256: не использовать его для Ethereum addresses/transaction signing.

### 5.2. HMAC

`hmac(Mac::hmac_sha256,key,message)` или `hmac_sha512` возвращает raw bytes.
Ключ непустой, до 64 KiB, message до 16 MiB. Приложение выбирает
достаточно случайный key или официальный secret поставщика, не пароль
пользователя напрямую. `verify_hmac` проверяет полный MAC без принятия
совпавшего префикса, используя CRYPTO_memcmp. `constant_time_equal`
не скрывает длину; при равной длине время не зависит от содержимого.

```cpp
#include <qxs/crypto.hpp>
#include <qxs/encoding.hpp>

qxs::Result<std::string> signature_base64(qxs::crypto::ByteView secret,
                                         std::string_view prehash)
{
    auto tag=qxs::crypto::hmac(qxs::crypto::Mac::hmac_sha256,secret,
                              qxs::encoding::bytes(prehash));
    if (!tag) return std::unexpected(tag.error());
    return qxs::encoding::base64_encode(*tag);
}
```

Этот пример только преобразует переданные байты, не определяет схему
prehash конкретного API. Для разных поставщиков нужны разные схемы и
точная официальная документация. HMAC secret, prehash с credentials и
итоговую подпись не писать в автоматические логи.

### 5.3. RSA и Ed25519

`Key` — move-only RAII owner `EVP_PKEY`, с PImpl. Public key import — SPKI
`PUBLIC KEY`. Private import — PKCS#8 (обычный или encrypted), traditional
`RSA PRIVATE KEY`. Ровно один PEM block, без ignored preamble/других блоков.
Пробелы CR/LF/TAB на краях допустимы. PEM до 64 KiB, passphrase до 1024
bytes. Password callback использует явный буфер и никогда не читает stdin.
PEM из доверенной конфигурации, не произвольный пользовательский upload.
Зашифрованный PEM может требовать вычислительных ресурсов на KDF.

RSA — 2048..8192 bit, обычный RSA key. RSA-PSS restricted key не
принимается (отдельный профиль ограничений), DSA, EC и прочие типы
отклоняются. Ed25519 поддерживает 32-byte raw private seed и public key.
OpenSSL public/pairwise checks при import. Private key не экспортируется;
`export_public_pem` возвращает только публичный ключ. Key move инвалидирует
исходный объект.

| Signature | Профиль |
|---|---|
| `rsa_pkcs1_sha256` | RSASSA-PKCS1-v1_5, SHA-256 |
| `rsa_pss_sha256` | RSASSA-PSS, SHA-256, MGF1 SHA-256, saltlen=32 |
| `ed25519` | PureEdDSA, one-shot, digest parameter NULL |

`sign(algorithm,message)` подписывает сообщение, а не предварительный
hash. `verify(algorithm,message,signature)` возвращает Result<bool>:
true — подпись корректна, false — неверная, unexpected — ошибка key,
алгоритма, ресурса или provider. Проверка размера signature выполняется
до EVP verify. Public-only ключ не может подписывать. При отрицательном
возврате EVP verification выдаётся provider error: fail closed.
Конкурентные const sign/verify создают отдельные contexts и используют
неизменяемый ключ; нельзя одновременно уничтожать или перемещать Key.
Не реализуем blockchain transaction encoding, recovery id, secp256k1,
Ed25519ph/ctx, JWT validation, certificate authorization или HSM binding.

### 5.4. Secret и CSPRNG

`random_bytes(n)` использует RAND_bytes, `random_secret(n)` — RAND_priv_bytes.
Максимум 16 MiB. При ошибке генератора не возвращаем частичные данные и
не заменяем CSPRNG на mt19937. `Secret::copy` — явная копия исходного
секретного диапазона. Secret нельзя копировать, можно перемещать, view()
не владеет памятью. Его destructor и move assignment очищают собственные
байты через OPENSSL_cleanse. Обычный vector/string caller и внутренние
копии провайдера не становятся Secret автоматически. Для полной защиты
секретов дополнительно нужны OS controls (core dumps, swap, memory
locking), ограничение прав и lifecycle key management.

### 5.5. AES-256-GCM

`aes256gcm_seal(key,plaintext,aad)` требует ровно 32-byte key и
генерирует 12-byte random nonce. Возвращает `Sealed {nonce,ciphertext,tag}`
с 16-byte authentication tag. Plaintext и AAD — каждый до 16 MiB.
AAD аутентифицируется, но не скрывается. Не вводим собственный wire format.
Приложение обязано сохранять все поля, версию формата и идентификатор key,
а при открытии передавать исходный AAD. Для файловых данных можно хранить
версию/назначение/идентификатор записи в AAD.

`aes256gcm_open(key,sealed,aad)` возвращает Secret только при успешном
EVP_DecryptFinal_ex. При неправильном key/nonce/tag/AAD/ciphertext —
ошибка authentication_failed, временный plaintext уничтожается и
обнуляется. Никакого "best-effort" частичного plaintext.

Для одного key недопустимо повторение nonce. Seal не принимает nonce
caller, но случайная генерация всё равно не математическая гарантия
уникальности. Управление ключом, ротация и число invocations —
ответственность приложения; при random IV соблюдать лимит NIST SP 800-38D
(не более 2^32 invocations на key во всех экземплярах и существенно
меньше на практике согласно политике приложения). Не использовать
тестовые all-zero keys в реальном приложении. Не применять один key
для разных криптографических назначений. AES-GCM не заменяет TLS,
ключевой обмен или схему password-based encryption.

## 6. Encoding

Кодирование не скрывает содержимое. Base64/HEX — не encryption.
Все операции работают с byte strings, а не Unicode code points.

| Формат | Encode | Decode |
|---|---|---|
| HEX | lowercase по умолчанию, upper опционально | оба регистра, ровные пары |
| Base64 | стандартный алфавит +/, обязательный padding | точный padding и canonical pad bits |
| Base64URL | -_, без padding | без `=`, без смешения алфавитов |
| Percent | unreserved остаются, остальные %XX uppercase | строгие пары %XX, прочие байты без изменения |

По RFC 4648, разные строки с ненулевыми неиспользуемыми pad bits не
должны проходить строгий decoder. `Zg==` — `f`, `Zh==` отклоняется.
Whitespace, частичный hex, `0x`, лишний padding и недопустимые символы
отклоняются. Пустое сообщение допустимо. Error invalid_argument для
неизвестного профиля или недопустимого limit, illegal_byte_sequence для
неверного синтаксиса, value_too_large при ограничении длины.

Max bytes 16 MiB (исходные данные или результат decode). Encoded output
может быть больше: HEX ×2, Base64 примерно ×4/3, percent до ×3. При decode
проверяется размер входа и ожидаемый размер до allocation; lower limit
можно указать явно. Возвращается полный результат, не partial prefix.

RFC 3986 percent encoding предназначен для одного URI component. Не
применять его к целому URL (например, `https://` будет закодирован).
`+` — буквальный плюс, не пробел; это НЕ x-www-form-urlencoded.
Percent decode не проверяет UTF-8, разрешённость пути или SSRF и не
нормализует `..`, `%2f`, `%00`. Используй QXS::net для URL validation и
передавай query component согласно требованиям конкретного протокола.

## 7. Общие ошибки, владение и ресурсы

Все ожидаемые ошибки формата, переполнения, пределов и provider доступны
через QXS Result на основе std::expected. Не вызывать `.value()` без
проверки на данных пользователя. Стандартные операции выделения памяти
и форматирования могут выбрасывать std::bad_alloc; компонент не обещает
полную exception-free работу при глобальном OOM. `noexcept` указано
только там, где функция не выделяет память/не вызывает throwing API.
Ошибки внутренних инвариантов checked big integer не являются нормальной
ветвью: все размеры доказываются статическими пределами выше.

Пределы — логические, не ограничивают весь RSS процесса. Большие
криптографические операции, RSA import/sign, rolling snapshot и большие
Decimal aggregates синхронны относительно caller. Выполнять их на
прикладном worker pool, если это важно для задержек Asio strand.
Не добавляем скрытые threads, зависимости от сети или DB.

## 8. Тесты и приёмка

В текущем порядке разработки исходники этапов 9–12 вносятся до полной
интеграционной сборки владельцем. Отсутствие такой сборки не означает,
что проверка пройдена. Тесты сохраняются и выполняются при общей приёмке.

| CTest | Назначение |
|---|---|
| `qxslib.decimal` | Границы, grammar, все rounding modes, ticks, grid, aggregates |
| `qxslib.decimal_oracle` | 13 694 сверки с точной Python Fraction, deterministic seed |
| `qxslib.money` | Asset mismatch, Price direction, fee, negative balance, overflow |
| `qxslib.math` | Exhaustive int8/uint8, 64-bit reference, статистика и merge |
| `qxslib.crypto` | SHA/HMAC/Ed25519/AES-GCM vectors, tamper, bounds, concurrent signatures |
| `qxslib.crypto_rsa` | Реальные временные RSA keys, encrypted PKCS8, CLI sign/verify |
| `qxslib.encoding` | RFC vectors, strict canonical decoding, roundtrip всех байтов |

Python fixtures используют только stdlib и локальный OpenSSL CLI.
Ключи генерируются в приватном временном каталоге и удаляются после теста.
Реальные учётные данные, биржевые запросы и внешний Интернет не нужны.
Нет assert-only проверок, сохраняем тесты в Release. При полной сборке
на момент этапа 10 ожидается 29 CTest (28 при JSON=OFF для TSan).

Для отложенной отдельной сборки новых targets:

```bash
cmake --fresh -S . -B build/stage10-only -G Ninja \
    -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_FLAGS="-Werror" \
    -DQXSLIB_BUILD_TESTS=ON \
    -DQXSLIB_BUILD_JSON=OFF -DQXSLIB_BUILD_LOG=OFF \
    -DQXSLIB_BUILD_NET=OFF -DQXSLIB_BUILD_HTTP=OFF \
    -DQXSLIB_BUILD_WEBSOCKET=OFF -DQXSLIB_BUILD_SERVER=OFF \
    -DQXSLIB_BUILD_POSTGRES=OFF -DQXSLIB_BUILD_SQLITE=OFF \
    -DQXSLIB_BUILD_JOURNAL=OFF \
    -DQXSLIB_BUILD_DECIMAL=ON -DQXSLIB_BUILD_MONEY=ON \
    -DQXSLIB_BUILD_MATH=ON -DQXSLIB_BUILD_CRYPTO=ON \
    -DQXSLIB_BUILD_ENCODING=ON
cmake --build build/stage10-only --parallel 2
ctest --test-dir build/stage10-only --output-on-failure
```

Ожидается 9/9 с Core/Foundation. Дополнительно Debug/Release, ASan/UBSan,
TSan, целевые stress tests, 5 отдельных новых независимых CMake consumer
projects, проверка MONEY без DECIMAL (ожидаемая ошибка), четыре umask.
Общая приёмка обязана включать настоящий postgres_real из этапа 9;
никаких пропущенных тестов в финальной приёмке.

## 9. Документация и стандарты

- Boost.Multiprecision 1.90: https://www.boost.org/doc/libs/1_90_0/libs/multiprecision/doc/html/boost_multiprecision/tut/ints/cpp_int.html
- OpenSSL 3.0 migration guide: https://docs.openssl.org/3.0/man7/migration_guide/
- EVP digest: https://docs.openssl.org/3.5/man3/EVP_DigestInit/
- EVP MAC: https://docs.openssl.org/3.5/man3/EVP_MAC/
- EVP signature: https://docs.openssl.org/3.5/man3/EVP_DigestSignInit/
- Ed25519: https://docs.openssl.org/3.5/man7/EVP_SIGNATURE-ED25519/
- PEM import: https://docs.openssl.org/3.5/man3/PEM_read_bio_PrivateKey/
- Key checks: https://docs.openssl.org/3.5/man3/EVP_PKEY_check/
- AEAD: https://docs.openssl.org/3.5/man3/EVP_EncryptInit/
- CSPRNG: https://docs.openssl.org/3.5/man3/RAND_bytes/
- Constant-time comparison: https://docs.openssl.org/3.5/man3/CRYPTO_memcmp/
- RFC 3986 URI: https://www.rfc-editor.org/rfc/rfc3986
- RFC 4648 encodings: https://www.rfc-editor.org/rfc/rfc4648
- RFC 4231 HMAC test vectors: https://www.rfc-editor.org/rfc/rfc4231
- RFC 8032 Ed25519 test vectors: https://www.rfc-editor.org/rfc/rfc8032
- NIST SP 800-38D GCM: https://csrc.nist.gov/pubs/sp/800/38/d/final
