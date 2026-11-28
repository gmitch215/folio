// emscripten glue reads self.location.href in a worker-like scope
globalThis.location ??= { href: 'http://localhost/' };
