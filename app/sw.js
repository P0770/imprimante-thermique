// Mode hors ligne : réseau d'abord (pour recevoir les mises à jour), sinon la copie gardée
const CACHE = "tickets-v2";
const FICHIERS = ["./", "./index.html", "./manifest.webmanifest", "./icone.svg", "./icone-192.png", "./icone-512.png"];

self.addEventListener("install", function (e) {
  e.waitUntil(caches.open(CACHE).then(function (c) { return c.addAll(FICHIERS); }));
  self.skipWaiting();
});

self.addEventListener("activate", function (e) {
  e.waitUntil(caches.keys().then(function (cles) {
    return Promise.all(cles.filter(function (k) { return k != CACHE; }).map(function (k) { return caches.delete(k); }));
  }));
});

self.addEventListener("fetch", function (e) {
  if (e.request.method != "GET") return;
  e.respondWith(
    fetch(e.request).then(function (reponse) {
      const copie = reponse.clone();
      caches.open(CACHE).then(function (c) { c.put(e.request, copie); });
      return reponse;
    }).catch(function () { return caches.match(e.request); })
  );
});
