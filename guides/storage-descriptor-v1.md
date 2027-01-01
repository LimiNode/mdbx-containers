# Phase A — physical descriptors for maps and singletons

[Русская версия](storage-descriptor-v1-RU.md)

**Candidate for review, not a published format.** This is the first
standalone implementation proposal under the [storage design](storage-compatibility-design.md).
Version 1 here is a **descriptor** version, not a library, catalog, table
data or sync version. No existing bytes change. Do not write these examples
into an environment.

## Boundary

Describe one built-in non-duplicate `KeyValueTable<K,V>` or the proposed
`ValueTable<V>` extension ([#405](https://github.com/LimiNode/mdbx-containers/pull/405))
using the [existing codecs](../include/mdbx_containers/detail/utils.hpp). Construct
from known local codec policy, validate bounded bytes without opening an
environment, and compare validated descriptors exactly. A match means the
same representation **and permitted domain**; it proves neither valid row
contents nor their provenance. The future admission layer must still check
the actual DBI and validate incoming data.

No public registry, runtime type names, DBI name or number, incarnation,
catalog revision, application schema, origin, progress or access policy
here. No changes to serialization, comparators, transaction admission,
DBI opens, backup, capture, wire or migration. No dependency on sync.
Unsupported types must remain usable with today's API: reject requests
for their descriptor, do not add a blanket assertion to the table template.

## Proposed fixed 20 octets

Offsets are zero-based. Every field is an unsigned octet except the
four-byte signature. No padding, implicit host order, C++ object images,
variable-length fields or extensions.

| Offset | Meaning |
| --- | --- |
| 0–3 | ASCII `MXFD` = `4d 58 46 44`. |
| 4 | Descriptor version 1. |
| 5 | Table kind 1: key/value without duplicates. Kind 2: zero-key singleton. Neither has auxiliary DBIs. |
| 6 | Persistent flag profile: 0 = defaults, 1 = only `MDBX_INTEGERKEY`. Not a native flag mask. |
| 7 | Built-in key comparator: 1 = forward bytewise, 2 = native unsigned integer. |
| 8–13 | Key tuple, defined below. |
| 14–19 | Value tuple, same field order. |

Each tuple is `codec, revision, domain_bits, storage_bytes, order, transform`.
Revision is 1. Order: 0 = inapplicable, 1 = little, 2 = big. **N** means
write 1 or 2 for the actual host, never a placeholder. Transform: 0 =
direct bits or zero extension, 1 = signed bias, 2 = sortable floating
rank. The role and codec determine the interpretation. Only the following
combinations are valid; numbers are decimal except in hex examples.

| Role / codec | Domain bits | Storage bytes | Order | Transform |
| --- | --- | --- | --- | --- |
| Key 1: unsigned | 8, 16, 32, 64 | I | N | 0 |
| Key 2: signed | 8, 16, 32, 64 | I | N | 1 |
| Key 3: bool | 1 | 4 | N | 0 |
| Key 4: code unit | 8, 16, 32 | 4 | N | 0 |
| Key 5: IEEE binary32/64 | 32, 64 | bits / 8 | N | 2 |
| Key 1 / 2: wide unsigned / signed | 128 | 16 | 2 | 0 / 1 respectively |
| Key or value 6: octet string | 0 | 0 | 0 | 0 |
| Value 1 / 2: unsigned / signed | 8, 16, 32, 64 | bits / 8 | 0 for 8 bits, else N | 0 |
| Value 5: IEEE binary32/64 | 32, 64 | bits / 8 | N | 0 |

- **I** is 4 bytes for 8/16-bit domains, 4 or 8 for 32-bit domains
  and 8 for 64-bit domains. Pick the actual storage trait, never the
  smallest possible width: `long` and `unsigned long` use 8 even on LLP64.
  For all key rows except octets and 128-bit use flags/comparator (1,2);
  for those two exceptions use (0,1). All N fields in one descriptor
  agree. Opposite host orders differ only if an N field is present. Never
  normalize a foreign descriptor to the decoding host.
- Require eight-bit bytes, exact unpadded widths and two's complement for
  signed integers. Integer domains cover all values of the specified width
  (sign included). Widen before flipping the physical high bit for signed
  keys, including sign extension. For 128 bits use the existing big-endian
  bytewise codec when available. `bool` admits only 0 and 1. Treat plain
  `char`, `wchar_t`, `char16_t` and `char32_t` as unsigned object bits
  of the stated width, not Unicode scalar validation. Signed and unsigned
  char use the integer rows.
- Require IEEE layout with native integer byte order. Reject NaN keys,
  map either input zero to positive zero, complement negative bits and
  flip the high bit for non-negative inputs. Infinities and subnormals
  are valid. Reject NaN and negative-zero **ranks** on decode. Float
  values are native object bytes, not ranks: no zero folding or NaN
  filtering is implied. Do not promise NaN payload preservation across
  arithmetic or language-level copies.
- Kind 2 uses the exact key profile of `uint32_t`, including native width
  and byte order. Binding accepts no rows or exactly one row with key zero.
  Matching flags or contents never allow a kind 1/2 substitution. The
  descriptor domain gains 44 combinations (two possible native widths,
  two orders, eleven value profiles); the 409 kind 1 encodings do not change.
  Readers that do not know kind 2 must reject it.
- Codec 6 covers `std::string` and default-allocator vectors of `char`,
  `unsigned char`, `uint8_t` and (C++17) `std::byte`. Zero widths mean
  octets with length supplied by MDBX, no terminator or text encoding.
  Empty values and embedded NULs are valid. Native key length and value
  limits apply separately. No numeric parsing of string keys.
- Match aliases by actual traits, not spelling. Integer values are native
  scalar bytes, never widened or biased. No descriptor yet for bool or
  code-unit **values**, wide integer values, non-octet containers,
  enums, arbitrary trivially copyable objects, composite/custom codecs,
  custom comparators, duplicate flags or other table kinds. Do not
  fall back to opaque bytes. A new combination needs an explicit version
  decision and negative compatibility tests.

## Candidate golden bytes (little-endian hosts)

Concatenate the three hex groups. They are expected descriptors, **not**
captured database records. For example, on both hosts the current
`long(-1)` key is `ffffffffffffff7f`, but the value occupies four or
eight bytes. An input `-0.0f` key is `00000080`; a native `-0.0`
value can be `0000000000000080`.

```text
# K / V                            header             key          value
uint8_t / uint32_t                 4d58464401010102   010108040100 010120040100
int16_t / std::string              4d58464401010102   020110040101 060100000000
float / double                     4d58464401010102   050120040102 050140080100
long / long (LLP64)                4d58464401010102   020120080101 020120040100
long / long (LP64)                 4d58464401010102   020140080101 020140080100
wchar_t / uint8_t (16-bit domain)  4d58464401010102   040110040100 010108010000
wchar_t / uint8_t (32-bit domain)  4d58464401010102   040120040100 010108010000
bool / int8_t                      4d58464401010102   030101040100 020108010000
__int128 / std::string             4d58464401010001   020180100201 060100000000
std::string / std::string          4d58464401010001   060100000000 060100000000
```

## Acceptance for a separate implementation PR

- Pure internal C++11/17 descriptor construction and bounded validation
  only. No policy switch. Require exactly 20 accessible octets, reject
  null input and every invalid combination before use. Validate without
  trusting alignment, allocating from lengths or partially publishing a
  result. Unknown version/profile, malformed tuple, unsupported local
  representation and valid-but-different descriptor all deny admission;
  distinguish incompatibility from invalid input.
- Compare independent golden bytes on LP64 and LLP64, opposite-endian
  fixtures and the actual key/value serializers, DBI flags and domain
  limits. Cover integer extremes, aliases, plain char signedness, safe
  and fast integer options, floating ranks including both zero inputs,
  infinities, subnormals and invalid ranks, string NULs and optional 128-bit
  support. A parsed foreign format is not permission to use it locally.
- Boundary fixtures: all truncated lengths 0–19, extra octet, unaligned
  valid input (must succeed), wrong magic/kind, unknown IDs or revisions,
  mixed native orders, invalid widths and mismatched comparator/flags.
  Include a valid different format that collides on row bytes. Keep
  unmarked legacy files and raw replication **outside** this PR.
  Run installed consumers with sync on and off on Linux and Windows.
