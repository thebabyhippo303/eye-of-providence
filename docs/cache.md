# Per-game shader collection

The host decides whether to retain GPU data, which game owns it, and where it lives. The offscreen API does not require a title list, a reference machine, a boot record, or a shader harvest. A renderer can start with an empty store.

The [cache example](../examples/cache.cpp) uses two independent, in-memory stores. It submits the same frame as game A, game B, then game A again using only its saved entries. It compares the resulting pictures byte for byte. The argument supplies the console. The store associated with the host’s game supplies its identity.

```sh
./bin/eop_cache ps2 ./share/eye-of-providence/eye.ngsf
./bin/eop_cache psp ./share/eye-of-providence/prism.ngef
```

From a source build, replace `./bin` with `./build` and `./share/eye-of-providence` with `./examples`.

| Policy | Open call or callbacks |
|---|---|
| No collection | `eop_open(console, scale)` or `eop_open_cached(console, scale, NULL)` |
| Collect only | Supply `store` and leave `load` null. |
| Use an existing store without changing it | Supply `load` and leave `store` null. |
| Collect and reuse | Supply both callbacks. |

## Host contract

Pass a pointer to an `EopCache` descriptor when opening the context. The renderer copies the descriptor. Keep `user` and its backing state alive until `eop_close` returns. Callbacks can run concurrently on worker threads. Protect shared data, and copy key and value bytes before returning. Avoid re-entering the renderer from a callback.

The load function returns 0 on a miss. On a hit it returns the full size. It copies the value only when the destination is non-null and has sufficient capacity. A common pattern is a size query followed by another load into a correctly sized buffer. The store function receives a key, a blob and their lengths. Keys are binary, so compare all bytes and lengths.

Keep one store per game or include your own game namespace in the lookup. An application can also share one store deliberately. A persistent implementation can use a database or files that the host owns. Use only data written by a trusted local application. Treat a driver or renderer change as a reason to start a separate cache.

These callbacks exchange opaque local backend data. The number of loads or stores is not a count of distinct shaders. The renderer still constructs general-purpose pipelines during initialization. A driver may maintain its own independent cache. For a warm-start measurement, compare repeated runs with the same application, renderer, driver, settings and hardware.
