# ADR 0025  Profile 持久化迁移到 SQLite

**状态**  已采纳，2026-12

## 背景

`neko::storage` 最初用自研行式文本文件保存 Profile 数据（`cookies.txt`、
`history.txt`、`bookmarks.txt`、`local_storage.txt`、`preferences.txt`、
`indexed_db.txt` 和加密的 `logins.dat`），每次修改都重写整个文件。
这种格式在数据量增长后没有查询能力，也无法为 IndexedDB 的未来游标/索引
提供可靠基础。

## 决定

- 所有 Profile 持久化数据统一存放在 `<profile>/profile.db`（SQLite 3），
  由 `neko::storage` 通过 `src/storage/src/sqlite_database.*` 封装；
  公共头文件不暴露 `<sqlite3.h>`。
- 表结构：`cookies`、`history`、`bookmarks`、`local_storage`、`preferences`、
  `idb_databases`、`idb_object_stores`、`idb_records`、`password_blob`。
- 写入使用事务（`BEGIN IMMEDIATE` / `COMMIT`）与预编译参数绑定；文本值
  原样存入，不再做百分号编码。
- 密码存储保持 AES-256-GCM：整个加密容器作为一个 BLOB 存入 `password_blob`
  （密钥仍为 `<profile>/login_key.bin`），因此 SQLite 文件不包含明文。
- 旧的 `.txt` / `logins.dat` 文件不自动迁移；新版本从空数据库开始（已知
  限制，后续可加一次性导入工具）。

## 取舍

- 引入 SQLite 作为基础设施依赖（Public Domain，Linux/Windows/macOS 可用），
  换取事务性、并发读写和后续查询/索引能力。
- 每个 Store 持有独立连接，同一进程内由 SQLite 串行化写事务；SQLite
  公共头文件只出现在 storage 内部实现中。
- 各 Store 的内存镜像与公开 API 保持不变，避免影响 BrowserController/UI。

## 验证

`tests/unit/storage/storage_test.cpp` 覆盖 SQLite 文件头、各 Store 往返、
密码明文不落盘与错误密钥拒绝覆盖；`idb_test.cpp` 覆盖 IndexedDB 三表往返。
