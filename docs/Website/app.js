/* SPDX-License-Identifier: GPL-2.0-or-later */
(function () {
  "use strict";

  var root = document.documentElement;
  var themeKey = "schos-theme";

  // This runs in the head so the saved appearance reaches the first paint.
  try {
    var saved = localStorage.getItem(themeKey);
    if (saved === "system") root.removeAttribute("data-theme");
    else if (saved === "light" || saved === "dark") root.setAttribute("data-theme", saved);
  } catch (error) { /* Use the page's default appearance. */ }

  root.addEventListener("nv:theme", function (event) {
    try {
      localStorage.setItem(themeKey, event.detail.theme);
    } catch (error) { /* Keep the choice for this visit. */ }
  });

  document.addEventListener("DOMContentLoaded", function () {
    var bar = document.querySelector(".site-nav");

    function updateBar() {
      bar.toggleAttribute("data-scrolled", window.scrollY > 8);
    }

    if (bar) {
      window.addEventListener("scroll", updateBar, { passive: true });
      updateBar();
    }

    if (window.nv) window.nv.syncThemeControls(root.dataset.theme || "system");
  });
})();
