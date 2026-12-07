# Custom `QDataStream` Operators in `common/types/types.h` (`mandatoryFieldIds.ini` Corruption Gotcha)

## Root Cause (2026-12-06 17:29 Incident)
- `AmazonTemplate3` (`AmazonTemplate3/main.cpp`) includes `../../common/types/types.h` **before** calling:
  ```cpp
  qRegisterMetaType<QSet<QString>>();
  qRegisterMetaType<QHash<QString, QSet<QString>>>();
  qRegisterMetaType<QMap<QString, bool>>();
  ```
- `common/types/types.h` + `types.cpp` define custom `QDataStream` `operator<<` / `operator>>` overloads for `QSet<QString>`, `QMap<QString, bool>`, `QHash<QString, QSet<QString>>`, etc. (for example, `QSet<QString>` serializes element count as `QString::number(nElements)` instead of Qt 6's built-in binary `quint32`).
- If any standalone CLI binary or test executable calls `qRegisterMetaType<QSet<QString>>()` or `qRegisterMetaType<QMap<QString, bool>>()` **without** `#include "../../common/types/types.h"` visible at the point of template instantiation:
  1. Qt registers its **built-in** `QDataStream` operators instead of `common/types/types.cpp`'s custom operators.
  2. Reading `mandatoryFieldIds.ini` (`attrMandatoryAlways`, `[attributesReviewed]/*`, `[<productType>]/attrMandatory`) silently fails to deserialize existing GUI-saved `@Variant(...)` values (yielding empty `QSet` / `QMap`).
  3. Any subsequent `_saveInSettings()` call overwrites `attrMandatoryAlways` with an empty set and writes `[<productType>]/attrMandatory` in Qt's incompatible built-in binary format.

## Rule
- **Every** executable (`main.cpp`, `tools/template_cli.cpp`, etc.) that reads or writes `WorkingDirectoryManager` / `AmazonTemplate3Lib` `.ini` files **MUST** `#include "../../common/types/types.h"` at the top of its translation unit before calling `qRegisterMetaType<...>()`.
