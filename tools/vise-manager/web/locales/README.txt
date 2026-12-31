Adding a language to VISE Manager only requires one JSON file:

1. Copy en.json to <code>.json (BCP-47 tag, up to 20 characters, e.g. ja.json, de.json, zh-TW.json).
2. Update "_meta" with "code", "name" (native display name), "englishName",
   and "direction" ("ltr" or "rtl").
3. Translate the values inside "messages" while keeping {placeholder} tokens
   unchanged. Plural entries accept CLDR category objects such as
   { "one": "...", "other": "..." }.

Two ways to load a new language file:
- Built-in (for contributors): place <code>.json in this folder
  (tools/vise-manager/web/locales/). build.rs automatically embeds and
  registers it at compile time with no Rust or JS changes required.
- Runtime drop-in (no rebuild): place <code>.json in <exe_dir>/locales/ or
  %LOCALAPPDATA%\VISE\manager-locales\ and restart VISE Manager.

Any missing keys automatically fall back to English (en.json).
