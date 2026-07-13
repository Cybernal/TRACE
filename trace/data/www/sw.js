// Shot Timer app-shell service worker.
// Caches ONLY the shell (page + icons + manifest) so the home-screen icon
// opens even when the pinned address is dead — the page then runs its own
// rediscovery. Live data (WebSocket, JSON endpoints, exports) is never cached.
const C='sns-shell-v1';
const SHELL=['/','/icon-192.png','/icon-512.png','/apple-touch-icon.png'];
self.addEventListener('install',e=>{
  e.waitUntil(caches.open(C).then(c=>c.addAll(SHELL)).then(()=>self.skipWaiting()));
});
self.addEventListener('activate',e=>{
  e.waitUntil(caches.keys()
    .then(ks=>Promise.all(ks.filter(k=>k!==C).map(k=>caches.delete(k))))
    .then(()=>self.clients.claim()));
});
self.addEventListener('fetch',e=>{
  const u=new URL(e.request.url);
  if(e.request.method!=='GET'||u.origin!==self.location.origin)return;
  if(e.request.mode==='navigate'||u.pathname==='/'){
    // network-first: fresh UI when the puck answers, cached shell when not
    e.respondWith(fetch(e.request).then(r=>{
      const cp=r.clone(); caches.open(C).then(c=>c.put('/',cp)); return r;
    }).catch(()=>caches.match('/')));
  }else if(SHELL.includes(u.pathname)){
    e.respondWith(caches.match(e.request).then(r=>r||fetch(e.request).then(res=>{
      const cp=res.clone(); caches.open(C).then(c=>c.put(e.request,cp)); return res;
    })));
  }
});
