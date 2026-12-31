/* VISE Manager — Zero-dependency i18n runtime (supports built-in + external drop-in locale JSON packs) */
(() => {
  "use strict";

  const hasOwn = (obj, key) => Object.prototype.hasOwnProperty.call(obj, key);

  const state = {
    ready: false,
    setting: "auto",
    active: "en",
    autoMatched: "en",
    direction: "ltr",
    systemLocales: [],
    locales: [],
    fallbackLocale: "en",
    fallbackMessages: {},
    messages: {},
    externalDirs: [],
    warnings: [],
    pluralRules: null,
    fallbackPluralRules: null,
  };

  function makePluralRules(tag) {
    try {
      return new Intl.PluralRules(tag);
    } catch (_) {
      try {
        return new Intl.PluralRules("en");
      } catch (__) {
        return null;
      }
    }
  }

  function applyDocumentLocale() {
    const html = document.documentElement;
    if (!html) return;
    html.setAttribute("lang", state.active || "en");
    html.setAttribute("dir", state.direction === "rtl" ? "rtl" : "ltr");
  }

  function setBundle(bundle) {
    if (!bundle || typeof bundle !== "object") return;
    state.ready = true;
    state.setting = typeof bundle.setting === "string" ? bundle.setting : "auto";
    state.active = typeof bundle.active === "string" && bundle.active ? bundle.active : "en";
    state.autoMatched =
      typeof bundle.auto_matched === "string" && bundle.auto_matched ? bundle.auto_matched : state.active;
    state.direction = bundle.direction === "rtl" ? "rtl" : "ltr";
    state.systemLocales = Array.isArray(bundle.system_locales) ? bundle.system_locales : [];
    state.locales = Array.isArray(bundle.locales) ? bundle.locales : [];
    state.fallbackLocale = typeof bundle.fallback_locale === "string" ? bundle.fallback_locale : "en";
    state.fallbackMessages =
      bundle.fallback_messages && typeof bundle.fallback_messages === "object" ? bundle.fallback_messages : {};
    state.messages = bundle.messages && typeof bundle.messages === "object" ? bundle.messages : {};
    state.externalDirs = Array.isArray(bundle.external_dirs) ? bundle.external_dirs : [];
    state.warnings = Array.isArray(bundle.warnings) ? bundle.warnings : [];
    state.pluralRules = makePluralRules(state.active);
    state.fallbackPluralRules = makePluralRules(state.fallbackLocale);
    applyDocumentLocale();
  }

  function pickPlural(entry, count, rules) {
    const n = Number(count);
    let category = "other";
    if (rules && Number.isFinite(n)) {
      try {
        category = rules.select(n);
      } catch (_) {
        category = n === 1 ? "one" : "other";
      }
    } else if (n === 1) {
      category = "one";
    }
    if (hasOwn(entry, category) && typeof entry[category] === "string") return entry[category];
    if (hasOwn(entry, "other") && typeof entry.other === "string") return entry.other;
    for (const key of ["one", "zero", "few", "many", "two"]) {
      if (hasOwn(entry, key) && typeof entry[key] === "string") return entry[key];
    }
    for (const key of Object.keys(entry)) {
      if (typeof entry[key] === "string") return entry[key];
    }
    return "";
  }

  function interpolate(template, vars) {
    if (!vars || typeof vars !== "object") return template;
    return template.replace(/\{([A-Za-z0-9_]+)\}/g, (match, name) => {
      if (hasOwn(vars, name) && vars[name] !== undefined && vars[name] !== null) {
        return String(vars[name]);
      }
      return match;
    });
  }

  function resolveEntry(key) {
    if (hasOwn(state.messages, key)) return { raw: state.messages[key], rules: state.pluralRules };
    if (hasOwn(state.fallbackMessages, key)) return { raw: state.fallbackMessages[key], rules: state.fallbackPluralRules };
    return null;
  }

  function getTemplate(key, count) {
    const hit = resolveEntry(key);
    if (!hit) return key;
    if (typeof hit.raw === "string") return hit.raw;
    if (hit.raw && typeof hit.raw === "object") {
      return pickPlural(hit.raw, count !== undefined ? count : 0, hit.rules);
    }
    return String(hit.raw ?? key);
  }

  function t(key, vars) {
    const count =
      vars && hasOwn(vars, "pluralCount")
        ? vars.pluralCount
        : vars && hasOwn(vars, "count")
        ? vars.count
        : 0;
    const template = getTemplate(key, count);
    if (template === key && !resolveEntry(key)) return key;
    return interpolate(template, vars);
  }

  function has(key) {
    return hasOwn(state.messages, key) || hasOwn(state.fallbackMessages, key);
  }

  function applyStaticDom(root = document) {
    if (!root || typeof root.querySelectorAll !== "function") return;
    root.querySelectorAll("[data-i18n]").forEach((el) => {
      const key = el.getAttribute("data-i18n");
      if (key) el.textContent = t(key);
    });
    root.querySelectorAll("[data-i18n-placeholder]").forEach((el) => {
      const key = el.getAttribute("data-i18n-placeholder");
      if (key) el.setAttribute("placeholder", t(key));
    });
    root.querySelectorAll("[data-i18n-title]").forEach((el) => {
      const key = el.getAttribute("data-i18n-title");
      if (key) el.setAttribute("title", t(key));
    });
    root.querySelectorAll("[data-i18n-aria-label]").forEach((el) => {
      const key = el.getAttribute("data-i18n-aria-label");
      if (key) el.setAttribute("aria-label", t(key));
    });
  }

  function formatNumber(value) {
    const n = Number(value || 0);
    try {
      return n.toLocaleString(state.active || "en");
    } catch (_) {
      return n.toLocaleString("en-US");
    }
  }

  function formatDateTime(iso) {
    if (!iso) return "";
    const d = new Date(iso);
    if (Number.isNaN(d.getTime())) return String(iso);
    try {
      return d.toLocaleString(state.active || "en");
    } catch (_) {
      return d.toLocaleString();
    }
  }

  function formatDate(dateObj) {
    try {
      return dateObj.toLocaleDateString(state.active || "en");
    } catch (_) {
      return dateObj.toLocaleDateString();
    }
  }

  function localeDisplayName(code) {
    if (!code) return "";
    const low = String(code).toLowerCase();
    const match = state.locales.find((l) => String(l.code || "").toLowerCase() === low);
    return match ? match.name : code;
  }

  window.VISE_I18N = {
    setBundle,
    getTemplate,
    t,
    has,
    applyStaticDom,
    formatNumber,
    formatDateTime,
    formatDate,
    localeDisplayName,
    isReady: () => state.ready,
    getLocale: () => state.active,
    getSetting: () => state.setting,
    getAutoMatched: () => state.autoMatched,
    getDirection: () => state.direction,
    getLocales: () => state.locales.slice(),
    getSystemLocales: () => state.systemLocales.slice(),
    getExternalDirs: () => state.externalDirs.slice(),
    getWarnings: () => state.warnings.slice(),
  };
})();
