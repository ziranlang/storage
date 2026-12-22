addToLibrary({
  $zxStorage__deps: ["zx_storage_web_buffer"],
  $zxStorage: {
    database: undefined,
    changes: undefined,
    migration: undefined,
    marker: undefined,
    posted: undefined,
    refresh: undefined,
    decoder: undefined,
    text(pointer, length) {
      const units = HEAPU16.subarray(pointer >> 1, (pointer >> 1) + length);
      if (length >= 64) {
        zxStorage.decoder ??= new TextDecoder("utf-16le", { ignoreBOM: true });
        const decoded = zxStorage.decoder.decode(units);
        if (!decoded.includes("\ufffd")) {
          return decoded;
        }
      }
      let text = "";
      for (let at = 0; at < length; at += 8192) {
        text += String.fromCharCode.apply(null, units.subarray(at, at + 8192));
      }
      return text;
    },
    write(slot, text) {
      const pointer = _zx_storage_web_buffer(slot, text.length) >> 1;
      const heap = HEAPU16;
      for (let i = 0; i < text.length; i++) {
        heap[pointer + i] = text.charCodeAt(i);
      }
      return text.length;
    }
  },

  zx_storage_adapter_open__deps: [
    "$zxStorage",
    "zx_storage_web_buffer",
    "zx_storage_web_peer_begin",
    "zx_storage_web_peer_key",
    "zx_storage_web_peer_end",
    "zx_storage_web_opened",
    "zx_storage_web_fail"
  ],
  zx_storage_adapter_open: function () {
    let request;
    try {
      zxStorage.changes = new BroadcastChannel("ziran:documents:changed");
      zxStorage.changes.onmessage = (event) => {
        if (!Array.isArray(event.data) || !_zx_storage_web_peer_begin()) {
          return;
        }
        for (const key of event.data) {
          if (typeof key === "string") {
            _zx_storage_web_peer_key(zxStorage.write(0, key));
          }
        }
        _zx_storage_web_peer_end();
      };
      request = indexedDB.open("ziran-documents", 1);
    } catch {
      return 0;
    }
    request.onupgradeneeded = () => {
      const fresh = request.result;
      if (!fresh.objectStoreNames.contains("documents")) {
        fresh.createObjectStore("documents", { keyPath: "key" });
      }
      if (!fresh.objectStoreNames.contains("meta")) {
        fresh.createObjectStore("meta", { keyPath: "name" });
      }
    };
    request.onerror = () => _zx_storage_web_fail();
    request.onsuccess = () => {
      zxStorage.database = request.result;
      if (!_zx_storage_web_opened()) {
        zxStorage.database = undefined;
        request.result.close();
      }
    };
    return 1;
  },

  zx_storage_adapter_close_database__deps: ["$zxStorage"],
  zx_storage_adapter_close_database: function () {
    const database = zxStorage.database;
    zxStorage.database = undefined;
    try {
      database?.close();
    } catch {}
  },

  zx_storage_adapter_detach__deps: ["$zxStorage"],
  zx_storage_adapter_detach: function () {
    if (zxStorage.changes) {
      zxStorage.changes.onmessage = null;
    }
  },

  zx_storage_adapter_close_channel__deps: ["$zxStorage"],
  zx_storage_adapter_close_channel: function () {
    zxStorage.changes?.close();
    zxStorage.changes = undefined;
  },

  /* The page shows a window only in apps with one. */
  zx_storage_adapter_wake: function () {
    Module.zxUiWake?.();
  },

  zx_storage_adapter_post_begin__deps: ["$zxStorage"],
  zx_storage_adapter_post_begin: function () {
    zxStorage.posted = [];
  },

  zx_storage_adapter_post_key__deps: ["$zxStorage"],
  zx_storage_adapter_post_key: function (pointer, length) {
    zxStorage.posted.push(zxStorage.text(pointer, length));
  },

  zx_storage_adapter_post_send__deps: ["$zxStorage"],
  zx_storage_adapter_post_send: function () {
    const keys = zxStorage.posted;
    zxStorage.posted = undefined;
    zxStorage.changes?.postMessage(keys);
  },

  zx_storage_adapter_migrate__deps: [
    "$zxStorage",
    "zx_storage_web_buffer",
    "zx_storage_web_legacy_key",
    "zx_storage_web_covered",
    "zx_storage_web_migrate_scan",
    "zx_storage_web_migrated"
  ],
  zx_storage_adapter_migrate: function () {
    let transaction;
    try {
      transaction = zxStorage.database.transaction(["documents", "meta"], "readwrite", {
        durability: "strict"
      });
    } catch {
      return 0;
    }
    try {
      const length = localStorage.length;
      const keys = [];
      for (let index = 0; index < length; index++) {
        const key = localStorage.key(index);
        if (key !== null) {
          keys.push(key);
        }
      }
      for (const key of keys) {
        _zx_storage_web_legacy_key(zxStorage.write(0, key));
      }
    } catch {}
    zxStorage.migration = transaction;
    transaction.onabort = () => _zx_storage_web_migrated(0);
    transaction.oncomplete = () => _zx_storage_web_migrated(1);
    const markerRequest = transaction.objectStore("meta").get("documents-v2");
    markerRequest.onsuccess = () => {
      const marker = markerRequest.result;
      if (marker && Array.isArray(marker.keys)) {
        for (const key of marker.keys) {
          if (typeof key === "string") {
            _zx_storage_web_covered(zxStorage.write(0, key));
          }
        }
      }
      _zx_storage_web_migrate_scan();
    };
    return 1;
  },

  zx_storage_adapter_legacy_text__deps: ["$zxStorage"],
  zx_storage_adapter_legacy_text: function (pointer, length) {
    let text;
    try {
      text = localStorage.getItem(zxStorage.text(pointer, length));
    } catch {
      return -1;
    }
    return text === null ? 0 : Module.zxTextNew(text);
  },

  zx_storage_adapter_migrate_check__deps: [
    "$zxStorage",
    "zx_storage_web_migrate_absent"
  ],
  zx_storage_adapter_migrate_check: function (index, pointer, length) {
    const request = zxStorage.migration
      .objectStore("documents")
      .get(zxStorage.text(pointer, length));
    request.onsuccess = () => {
      if (request.result === undefined) {
        _zx_storage_web_migrate_absent(index);
      }
    };
  },

  zx_storage_adapter_migrate_put__deps: ["$zxStorage"],
  zx_storage_adapter_migrate_put: function (
    key,
    keyLength,
    namespace,
    namespaceLength,
    name,
    nameLength,
    text
  ) {
    zxStorage.migration.objectStore("documents").put({
      key: zxStorage.text(key, keyLength),
      namespace: zxStorage.text(namespace, namespaceLength),
      name: zxStorage.text(name, nameLength),
      text: Module.zxTextGet(text)
    });
  },

  zx_storage_adapter_marker_begin__deps: ["$zxStorage"],
  zx_storage_adapter_marker_begin: function () {
    zxStorage.marker = [];
  },

  zx_storage_adapter_marker_key__deps: ["$zxStorage"],
  zx_storage_adapter_marker_key: function (pointer, length) {
    zxStorage.marker.push(zxStorage.text(pointer, length));
  },

  zx_storage_adapter_marker_put__deps: ["$zxStorage"],
  zx_storage_adapter_marker_put: function () {
    const keys = zxStorage.marker;
    zxStorage.marker = undefined;
    zxStorage.migration.objectStore("meta").put({ name: "documents-v2", keys });
  },

  zx_storage_adapter_load__deps: [
    "$zxStorage",
    "zx_storage_web_buffer",
    "zx_storage_web_load_begin",
    "zx_storage_web_load_row",
    "zx_storage_web_loaded",
    "zx_storage_web_fail"
  ],
  zx_storage_adapter_load: function () {
    let transaction;
    try {
      transaction = zxStorage.database.transaction("documents", "readonly");
    } catch {
      return 0;
    }
    const request = transaction.objectStore("documents").getAll();
    request.onsuccess = () => {
      if (!_zx_storage_web_load_begin()) {
        return;
      }
      for (const row of request.result) {
        if (row && typeof row.key === "string" && typeof row.text === "string") {
          const keyLength = zxStorage.write(0, row.key);
          _zx_storage_web_load_row(keyLength, Module.zxTextNew(row.text));
        }
      }
      _zx_storage_web_loaded();
    };
    transaction.onabort = () => _zx_storage_web_fail();
    return 1;
  },

  zx_storage_adapter_write__deps: [
    "$zxStorage",
    "zx_storage_web_buffer",
    "zx_storage_web_compare",
    "zx_storage_web_settled"
  ],
  zx_storage_adapter_write: function (
    flight,
    cas,
    removes,
    keyText,
    namespaceText,
    nameText,
    textHandle
  ) {
    const key = Module.zxTextGet(keyText);
    const namespace = Module.zxTextGet(namespaceText);
    const name = Module.zxTextGet(nameText);
    const text = removes ? null : Module.zxTextGet(textHandle);
    let transaction;
    try {
      transaction = zxStorage.database.transaction("documents", "readwrite", {
        durability: "strict"
      });
      const store = transaction.objectStore("documents");
      if (cas) {
        const check = store.get(key);
        check.onsuccess = () => {
          const current = check.result;
          let verdict;
          try {
            verdict =
              current === undefined
                ? _zx_storage_web_compare(flight, 0)
                : typeof current.text === "string"
                  ? _zx_storage_web_compare(flight, Module.zxTextNew(current.text))
                  : 0;
          } catch {
            transaction.abort();
            return;
          }
          if (verdict !== 2) {
            transaction.abort();
            return;
          }
          if (text === null) {
            store.delete(key);
          } else {
            store.put({ key, namespace, name, text });
          }
        };
      } else if (text === null) {
        store.delete(key);
      } else {
        store.put({ key, namespace, name, text });
      }
    } catch {
      return 0;
    }
    transaction.oncomplete = () => _zx_storage_web_settled(flight, 1);
    transaction.onabort = () => _zx_storage_web_settled(flight, 0);
    transaction.onerror = () => {};
    return 1;
  },

  zx_storage_adapter_refresh_begin__deps: ["$zxStorage"],
  zx_storage_adapter_refresh_begin: function () {
    zxStorage.refresh = [];
  },

  zx_storage_adapter_refresh_key__deps: ["$zxStorage"],
  zx_storage_adapter_refresh_key: function (pointer, length) {
    zxStorage.refresh.push(zxStorage.text(pointer, length));
  },

  zx_storage_adapter_refresh_start__deps: [
    "$zxStorage",
    "zx_storage_web_buffer",
    "zx_storage_web_refresh_rows",
    "zx_storage_web_refresh_row",
    "zx_storage_web_refresh_done",
    "zx_storage_web_fail"
  ],
  zx_storage_adapter_refresh_start: function () {
    const keys = zxStorage.refresh;
    zxStorage.refresh = undefined;
    let transaction;
    try {
      transaction = zxStorage.database.transaction("documents", "readonly");
    } catch {
      return 0;
    }
    const store = transaction.objectStore("documents");
    const rows = keys.map((key) => store.get(key));
    transaction.onabort = () => _zx_storage_web_fail();
    transaction.oncomplete = () => {
      if (!_zx_storage_web_refresh_rows()) {
        return;
      }
      for (let i = 0; i < keys.length; i++) {
        const row = rows[i].result;
        _zx_storage_web_refresh_row(
          i,
          row !== undefined && typeof row.text === "string"
            ? Module.zxTextNew(row.text)
            : 0
        );
      }
      _zx_storage_web_refresh_done();
    };
    return 1;
  }
});
