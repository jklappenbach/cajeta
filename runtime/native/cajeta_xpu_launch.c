// === Cajeta runtime fragment — TEXTUALLY #included into cajeta_runtime.c ===
// --- Texture3D CPU sample/fetch ---------------------------------------------
// One voxel of the DECODED float volume: ((z*h + y)*w + x)*channels; absent G/B = 0, A = 1.
static inline caj_v4f cajeta_cpu_texel3d(const struct cajeta_cpu_texobj* t,
                                         int x, int y, int z) {
    const float* p = t->data +
        (((size_t) z * t->h + (size_t) y) * t->w + (size_t) x) * t->channels;
    caj_v4f c = { 0.0f, 0.0f, 0.0f, 1.0f };
    for (int i = 0; i < t->channels; ++i) c[i] = p[i];
    return c;
}

// CPU 3-D sampler — the lowering of `tex.sample(sampler, u, v, w)`, (u, v, w) in [0, 1].
// filterMode 0 = nearest / 1 = trilinear (texel-center); addressMode 0 = clamp / 1 = wrap.
caj_v4f __cajeta_xpu_cpu_tex3d_sample_rgba(void* texp, int32_t filterMode,
                                           int32_t addressMode, float u, float v,
                                           float w) {
    struct cajeta_cpu_texobj* t = (struct cajeta_cpu_texobj*) texp;
    caj_v4f zero = { 0.0f, 0.0f, 0.0f, 1.0f };
    if (!t || !t->data || t->w == 0 || t->h == 0 || t->d == 0) return zero;
    int W = (int) t->w, H = (int) t->h, D = (int) t->d;
    if (filterMode == 0) {
        int x = cajeta_tex_addr((int) floorf(u * (float) W), W, addressMode);
        int y = cajeta_tex_addr((int) floorf(v * (float) H), H, addressMode);
        int z = cajeta_tex_addr((int) floorf(w * (float) D), D, addressMode);
        return cajeta_cpu_texel3d(t, x, y, z);
    }
    float fx = u * (float) W - 0.5f;
    float fy = v * (float) H - 0.5f;
    float fz = w * (float) D - 0.5f;
    int x0 = (int) floorf(fx), y0 = (int) floorf(fy), z0 = (int) floorf(fz);
    float dx = fx - (float) x0, dy = fy - (float) y0, dz = fz - (float) z0;
    int cx0 = cajeta_tex_addr(x0,     W, addressMode);
    int cx1 = cajeta_tex_addr(x0 + 1, W, addressMode);
    int cy0 = cajeta_tex_addr(y0,     H, addressMode);
    int cy1 = cajeta_tex_addr(y0 + 1, H, addressMode);
    int cz0 = cajeta_tex_addr(z0,     D, addressMode);
    int cz1 = cajeta_tex_addr(z0 + 1, D, addressMode);
    caj_v4f c000 = cajeta_cpu_texel3d(t, cx0, cy0, cz0);
    caj_v4f c100 = cajeta_cpu_texel3d(t, cx1, cy0, cz0);
    caj_v4f c010 = cajeta_cpu_texel3d(t, cx0, cy1, cz0);
    caj_v4f c110 = cajeta_cpu_texel3d(t, cx1, cy1, cz0);
    caj_v4f c001 = cajeta_cpu_texel3d(t, cx0, cy0, cz1);
    caj_v4f c101 = cajeta_cpu_texel3d(t, cx1, cy0, cz1);
    caj_v4f c011 = cajeta_cpu_texel3d(t, cx0, cy1, cz1);
    caj_v4f c111 = cajeta_cpu_texel3d(t, cx1, cy1, cz1);
    caj_v4f a0 = c000 + (c100 - c000) * dx;
    caj_v4f b0 = c010 + (c110 - c010) * dx;
    caj_v4f a1 = c001 + (c101 - c001) * dx;
    caj_v4f b1 = c011 + (c111 - c011) * dx;
    caj_v4f e0 = a0 + (b0 - a0) * dy;
    caj_v4f e1 = a1 + (b1 - a1) * dy;
    return e0 + (e1 - e0) * dz;
}

// CPU 3-D texelFetch — exact voxel at integer (x, y, z), mip 0, unfiltered.
caj_v4f __cajeta_xpu_cpu_tex3d_fetch_rgba(void* texp, int32_t x, int32_t y,
                                          int32_t z) {
    struct cajeta_cpu_texobj* t = (struct cajeta_cpu_texobj*) texp;
    caj_v4f zero = { 0.0f, 0.0f, 0.0f, 1.0f };
    if (!t || !t->data || t->w == 0 || t->h == 0 || t->d == 0) return zero;
    int W = (int) t->w, H = (int) t->h, D = (int) t->d;
    int cx = x < 0 ? 0 : (x >= W ? W - 1 : x);
    int cy = y < 0 ? 0 : (y >= H ? H - 1 : y);
    int cz = z < 0 ? 0 : (z >= D ? D - 1 : z);
    return cajeta_cpu_texel3d(t, cx, cy, cz);
}

// CPU 3-D integer texelFetch — the int twin (raw 32-bit voxel bits read as i32).
caj_v4i __cajeta_xpu_cpu_tex3d_fetch_rgba_i32(void* texp, int32_t x, int32_t y,
                                              int32_t z) {
    struct cajeta_cpu_texobj* t = (struct cajeta_cpu_texobj*) texp;
    caj_v4i zero = { 0, 0, 0, 1 };
    if (!t || !t->data || t->w == 0 || t->h == 0 || t->d == 0) return zero;
    int W = (int) t->w, H = (int) t->h, D = (int) t->d;
    int cx = x < 0 ? 0 : (x >= W ? W - 1 : x);
    int cy = y < 0 ? 0 : (y >= H ? H - 1 : y);
    int cz = z < 0 ? 0 : (z >= D ? D - 1 : z);
    const int32_t* p = (const int32_t*) t->data +
        (((size_t) cz * t->h + (size_t) cy) * t->w + (size_t) cx) * t->channels;
    caj_v4i c = { 0, 0, 0, 1 };
    for (int i = 0; i < t->channels; ++i) c[i] = p[i];
    return c;
}

// --- Texture2DArray CPU sample ----------------------------------------------
// The lowering of `arr.sample(sampler, u, v, layer)`: `layer` is the clamped integer
// index, (u, v) normalized. Filtering is bilinear WITHIN a layer, never across layers.
caj_v4f __cajeta_xpu_cpu_tex2da_sample_rgba(void* texp, int32_t filterMode,
                                            int32_t addressMode, float u, float v,
                                            int32_t layer) {
    struct cajeta_cpu_texobj* t = (struct cajeta_cpu_texobj*) texp;
    caj_v4f zero = { 0.0f, 0.0f, 0.0f, 1.0f };
    if (!t || !t->data || t->w == 0 || t->h == 0 || t->d == 0) return zero;
    int W = (int) t->w, H = (int) t->h, D = (int) t->d;
    int z = layer < 0 ? 0 : (layer >= D ? D - 1 : layer);
    if (filterMode == 0) {
        int x = cajeta_tex_addr((int) floorf(u * (float) W), W, addressMode);
        int y = cajeta_tex_addr((int) floorf(v * (float) H), H, addressMode);
        return cajeta_cpu_texel3d(t, x, y, z);
    }
    float fx = u * (float) W - 0.5f;
    float fy = v * (float) H - 0.5f;
    int x0 = (int) floorf(fx), y0 = (int) floorf(fy);
    float dx = fx - (float) x0, dy = fy - (float) y0;
    int cx0 = cajeta_tex_addr(x0,     W, addressMode);
    int cx1 = cajeta_tex_addr(x0 + 1, W, addressMode);
    int cy0 = cajeta_tex_addr(y0,     H, addressMode);
    int cy1 = cajeta_tex_addr(y0 + 1, H, addressMode);
    caj_v4f t00 = cajeta_cpu_texel3d(t, cx0, cy0, z);
    caj_v4f t10 = cajeta_cpu_texel3d(t, cx1, cy0, z);
    caj_v4f t01 = cajeta_cpu_texel3d(t, cx0, cy1, z);
    caj_v4f t11 = cajeta_cpu_texel3d(t, cx1, cy1, z);
    caj_v4f a = t00 + (t10 - t00) * dx;
    caj_v4f b = t01 + (t11 - t01) * dx;
    return a + (b - a) * dy;
}

// --- TextureCube CPU sample -------------------------------------------------
// The lowering of `cube.sample(sampler, x, y, z)`: sample by DIRECTION (need not be
// normalized). Faces are z slices in +X,-X,+Y,-Y,+Z,-Z order, picked by major axis.
caj_v4f __cajeta_xpu_cpu_texcube_sample_rgba(void* texp, int32_t filterMode,
                                             int32_t addressMode, float x, float y,
                                             float z) {
    struct cajeta_cpu_texobj* t = (struct cajeta_cpu_texobj*) texp;
    caj_v4f zero = { 0.0f, 0.0f, 0.0f, 1.0f };
    if (!t || !t->data || t->w == 0 || t->h == 0 || t->d < 6) return zero;
    float ax = fabsf(x), ay = fabsf(y), az = fabsf(z);
    int face; float sc, tc, ma;
    if (ax >= ay && ax >= az) {
        ma = ax;
        if (x >= 0.0f) { face = 0; sc = -z; tc = -y; }
        else           { face = 1; sc =  z; tc = -y; }
    } else if (ay >= ax && ay >= az) {
        ma = ay;
        if (y >= 0.0f) { face = 2; sc =  x; tc =  z; }
        else           { face = 3; sc =  x; tc = -z; }
    } else {
        ma = az;
        if (z >= 0.0f) { face = 4; sc =  x; tc = -y; }
        else           { face = 5; sc = -x; tc = -y; }
    }
    if (ma == 0.0f) ma = 1.0f;
    float u = 0.5f * (sc / ma + 1.0f);
    float v = 0.5f * (tc / ma + 1.0f);
    int W = (int) t->w, H = (int) t->h;
    if (filterMode == 0) {
        int xi = cajeta_tex_addr((int) floorf(u * (float) W), W, addressMode);
        int yi = cajeta_tex_addr((int) floorf(v * (float) H), H, addressMode);
        return cajeta_cpu_texel3d(t, xi, yi, face);
    }
    float fx = u * (float) W - 0.5f;
    float fy = v * (float) H - 0.5f;
    int x0 = (int) floorf(fx), y0 = (int) floorf(fy);
    float dx = fx - (float) x0, dy = fy - (float) y0;
    int cx0 = cajeta_tex_addr(x0,     W, addressMode);
    int cx1 = cajeta_tex_addr(x0 + 1, W, addressMode);
    int cy0 = cajeta_tex_addr(y0,     H, addressMode);
    int cy1 = cajeta_tex_addr(y0 + 1, H, addressMode);
    caj_v4f c00 = cajeta_cpu_texel3d(t, cx0, cy0, face);
    caj_v4f c10 = cajeta_cpu_texel3d(t, cx1, cy0, face);
    caj_v4f c01 = cajeta_cpu_texel3d(t, cx0, cy1, face);
    caj_v4f c11 = cajeta_cpu_texel3d(t, cx1, cy1, face);
    caj_v4f a = c00 + (c10 - c00) * dx;
    caj_v4f b = c01 + (c11 - c01) * dx;
    return a + (b - a) * dy;
}

// --- Launch + module registration -------------------------------------------
// Marshal argv into the OptiX launch params (layout contract in NvptxOptixRayQuery.h)
// and run the RT-core pipeline. `optixHandle` keys the traversable/boxes lookups.
static void cajeta_xpu_launch_cuda_optix(struct cajeta_optix_rq* rq, void* argv,
                                         int64_t optixHandle) {
    void** av = (void**) argv;
    if (!av) return;
    int64_t asHandle = optixHandle;
    uint64_t trav = cajeta_xpu_optix_traversable(asHandle);
    if (!trav) {
        fprintf(stderr, "cajeta.xpu: OptiX ray-query launch '%s' missing "
                "traversable for AS handle %lld; not launching\n",
                rq->name, (long long) asHandle);
        return;
    }
    int rc;
    if (rq->shape == 1) {
        // Triangle nearest-hit: argv [AS, outT, outI].
        struct { uint64_t handle, outT, outI; } p;
        p.handle = trav;
        p.outT   = *(uint64_t*) av[1];
        p.outI   = *(uint64_t*) av[2];
        rc = cajeta_xpu_optix_launch_tri(rq->ptx, rq->ptxLen, rq->raygen,
                                         rq->prog1 /*closesthit*/, "" /*anyhit*/,
                                         rq->prog2 /*miss*/, &p, sizeof(p), 1);
    } else if (rq->shape == 2) {
        // Triangle candidate getters: argv [AS, out].
        struct { uint64_t handle, out; } p;
        p.handle = trav;
        p.out    = *(uint64_t*) av[1];
        rc = cajeta_xpu_optix_launch_tri(rq->ptx, rq->ptxLen, rq->raygen,
                                         "" /*closesthit*/, rq->prog1 /*anyhit*/,
                                         rq->prog2 /*miss*/, &p, sizeof(p), 1);
    } else if (rq->shape == 3) {
        // Committed-triangle per-launch: argv [AS, b0, b1, out, n], one ray per index.
        struct { uint64_t handle, b0, b1, out; uint32_t n; } p;
        p.handle = trav;
        p.b0     = *(uint64_t*) av[1];
        p.b1     = *(uint64_t*) av[2];
        p.out    = *(uint64_t*) av[3];
        p.n      = *(uint32_t*) av[4];
        rc = cajeta_xpu_optix_launch_tri(rq->ptx, rq->ptxLen, rq->raygen,
                                         rq->prog1 /*closesthit*/, "" /*anyhit*/,
                                         rq->prog2 /*miss*/, &p, sizeof(p), p.n);
    } else {
        // AABB candidate count: argv [AS, ox, oy, oz, out, n]; `boxes` is retained AS data.
        struct {
            uint64_t handle, originX, originY, originZ, out;
            uint32_t n;
            uint64_t boxes;
        } p;
        p.handle  = trav;
        p.originX = *(uint64_t*) av[1];
        p.originY = *(uint64_t*) av[2];
        p.originZ = *(uint64_t*) av[3];
        p.out     = *(uint64_t*) av[4];
        p.n       = *(uint32_t*) av[5];
        p.boxes   = cajeta_xpu_optix_accel_boxes(asHandle);
        if (!p.boxes) {
            fprintf(stderr, "cajeta.xpu: OptiX ray-query launch '%s' missing "
                    "boxes for AS handle %lld; not launching\n",
                    rq->name, (long long) asHandle);
            return;
        }
        rc = cajeta_xpu_optix_launch(rq->ptx, rq->ptxLen, rq->raygen,
                                     rq->prog1 /*is*/, rq->prog2 /*anyhit*/,
                                     rq->prog3 /*miss*/, &p, sizeof(p), p.n);
    }
    if (rc != 0)
        fprintf(stderr, "cajeta.xpu: OptiX ray-query launch '%s' failed (%d)\n",
                rq->name, rc);
}

// gpu-kernel-parity §10.5: a slow form never runs silently. At exit, every CUDA
// kernel whose per-element placement form ran (a native tile off wmma's alignment,
// coop-converting-store spec 2.5) is named once. The flag costs nothing per launch;
// it is read by a handler on the runtime's own exit chain, which the program and the
// JIT harness fire before the driver goes (libc atexit dangles in a JIT'd run).
void __cajeta_atexit_push(void (*fn)(void*), void* arg);
static void cajeta_xpu_report_placement(void* arg) {
    struct cajeta_xpu_module* m = (struct cajeta_xpu_module*) arg;
    int32_t v = 0;
    if (m->placeState == 2 && g_xpu_cuda.cuMemcpyDtoH
            && g_xpu_cuda.cuMemcpyDtoH(&v, m->placeG, sizeof v) == 0 && v)
        fprintf(stderr, "cajeta: note: [placement] %s: a load or store of a tile off "
                        "wmma's alignment took the per-element form (each lane's run "
                        "must be aligned; coop-converting-store spec 2.5)\n", m->name);
}

static void cajeta_xpu_launch_cuda(const char* kernelName,
                                   int32_t gridX, int32_t gridY, int32_t gridZ,
                                   int32_t blockX, int32_t blockY, int32_t blockZ,
                                   uint32_t sharedBytes, void* argv,
                                   int64_t streamHandle,
                                   int32_t specCount, const int32_t* specValues) {
    // Everything the runtime knows about this name, resolved once per launch
    // site and again only when a registration moves (cajeta_xpu_defer.c).
    struct caj_kres kresScratch;
    struct caj_kres* kres = caj_kres_get(kernelName, &kresScratch);
    // Read the ACTUAL AS argument's impl (POD offset 12), not a global resolve.
    if (kres->hasAccel || kres->rq) {
        void** av0 = (void**) argv;
        struct cajeta_kparams* kpx = kres->kp;
        int32_t asArgImpl = -1;            // this launch's AS arg impl (-1 = no AS arg)
        int64_t asPrimary = 0;             // its POD handle (offset 0)
        if (kpx && av0) {
            for (int i = 0; i < kpx->count; ++i)
                if (kpx->kind[i] == CAJETA_KP_ACCEL && av0[i]) {
                    asArgImpl = ((const int32_t*) av0[i])[3];
                    asPrimary = *(int64_t*) av0[i];
                    break;
                }
        }
        struct cajeta_optix_rq* rq = kres->rq;
        if (rq && cajeta_xpu_optix_available() && asPrimary) {
            int64_t optixHandle = 0;
            if (asArgImpl == CAJ_AS_IMPL_OPTIX)
                optixHandle = asPrimary;
            else if (asArgImpl == CAJ_AS_IMPL_SOFTWARE_BVH)
                optixHandle = caj_cuda_as_resolve_optix(asPrimary);
            if (optixHandle) {
                cajeta_xpu_launch_cuda_optix(rq, argv, optixHandle);
                return;
            }
        }
    }
    struct cajeta_xpu_module* e = kres->mod;
    if (e && !e->function) {
        pthread_mutex_lock(&g_xpu_cuda_lock);
        if (!e->module) {
            if (g_xpu_cuda.cuModuleLoadData(&e->module, e->image) != 0)
                e->module = NULL;
        }
        if (e->module && !e->function) {
            if (g_xpu_cuda.cuModuleGetFunction(&e->function, e->module,
                                               kernelName) != 0)
                e->function = NULL;
        }
        pthread_mutex_unlock(&g_xpu_cuda_lock);
    }
    void* fn = e ? e->function : NULL;
    void* mod = e ? e->module : NULL;
    if (!fn) {
        cajeta_xpu_note_launch_refusal(kernelName, CAJ_XPU_CUDA);
        fprintf(stderr, "cajeta.xpu: no registered kernel '%s' to launch\n",
                kernelName);
        return;
    }
    // The device code reads these buffers in words (the compiler proved the
    // offsets aligned and registered the parameters): a base that is not
    // word-aligned would be a misaligned-address fault that takes the context
    // with it. Refused here, by name.
    if (kres->alignChecked && argv) {
        const struct cajeta_kparams* kp = kres->kp;
        for (int i = 0; i < kp->count; ++i) {
            if (kp->align[i] <= 1 || kp->kind[i] != CAJETA_KP_BUFFER) continue;
            const void* slot = ((void**) argv)[i];
            cajeta_cudeviceptr base = slot ? *(const cajeta_cudeviceptr*) slot : 0;
            if (base & (cajeta_cudeviceptr) (kp->align[i] - 1)) {
                cajeta_xpu_note_launch_refusal(kernelName, CAJ_XPU_CUDA);
                g_xpu_refusal_reason = 1;
                fprintf(stderr,
                        "cajeta.xpu: not launching '%s': buffer parameter %d is "
                        "based at 0x%llx, and the kernel reads it in %d-byte "
                        "words. Slice the buffer at a multiple of %d bytes.\n",
                        kernelName, i, (unsigned long long) base,
                        (int) kp->align[i], (int) kp->align[i]);
                return;
            }
        }
    }
    // An unbacked (0) texture/image handle would feed tex/suld a null object and FAULT.
    if (kres->needsXlat) {
        void** av = (void**) argv;
        struct cajeta_kparams* kp = kres->kp;
        if (kp && kp->count > 0 && av) {
            for (int i = 0; i < kp->count; ++i)
                if ((kp->kind[i] == CAJETA_KP_IMAGE ||
                     kp->kind[i] == CAJETA_KP_TEXTURE) && av[i] &&
                    *(int64_t*) av[i] == 0) {
                    cajeta_xpu_note_launch_failure();
                    fprintf(stderr, "cajeta.xpu: CUDA texture/storage-image alloc "
                            "failed (driver lacks cuArray/TexObject/SurfObject?); "
                            "not launching '%s'\n", kernelName);
                    return;
                }
        }
    }
    // Bound to its creating thread: a launch elsewhere finds no context and no-ops.
    if (g_xpu_cuda.cuCtxSetCurrent) g_xpu_cuda.cuCtxSetCurrent(g_xpu_cuda.ctx);

    // A kernel whose static Shared<T> went over the 48 KB PTX static cap had
    // its tiles relocated into one `extern .shared` block, which carries no
    // size in the PTX. The compiler registered the size; supply it here, and
    // above the cap also take the per-function opt-in the driver requires.
    // `max` rather than assignment: a kernel may ALSO have a runtime-sized
    // Shared<T> whose bytes came from the launch site.
    {
        uint32_t relocated = kres->dynShared;
        if (relocated > sharedBytes) sharedBytes = relocated;
        if (relocated > CAJETA_XPU_CUDA_STATIC_SHARED_CAP) {
            if (!g_xpu_cuda.cuFuncSetAttribute) {
                cajeta_xpu_note_launch_failure();
                fprintf(stderr,
                        "cajeta.xpu: '%s' needs %u bytes of shared memory, over "
                        "the %u-byte static cap, but this CUDA driver exports no "
                        "cuFuncSetAttribute to opt in with; not launching\n",
                        kernelName, relocated,
                        (unsigned) CAJETA_XPU_CUDA_STATIC_SHARED_CAP);
                return;
            }
            // 8 = CU_FUNC_ATTRIBUTE_MAX_DYNAMIC_SHARED_SIZE_BYTES.
            int setRc = g_xpu_cuda.cuFuncSetAttribute(fn, 8, (int) relocated);
            if (setRc != 0) {
                cajeta_xpu_note_launch_rejected(kernelName, CAJ_XPU_CUDA, setRc);
                fprintf(stderr,
                        "cajeta.xpu: '%s' asked for %u bytes of shared memory and "
                        "the driver refused the opt-in (%d). This device's "
                        "per-block maximum is below that; not launching\n",
                        kernelName, relocated, setRc);
                return;
            }
        }
    }
    // The kernel reads `(slot < count) ? values[slot] : default`, so count 0 clears.
    // Whether the module HAS the globals is asked of the driver once per load,
    // and a count of 0 over a count already 0 is not written again: that write
    // is a synchronous host copy, and it was paid by every launch of every
    // module that uses a specialization constant at all.
    int specWrote = 0;
    if (mod && g_xpu_cuda.cuModuleGetGlobal && g_xpu_cuda.cuMemcpyHtoD) {
        cajeta_cudeviceptr g; size_t gbytes;
        int32_t count = (specCount > 0 && specValues) ? specCount : 0;
        if (count > 60) count = 60;
        if (e->specState == 0) {
            if (g_xpu_cuda.cuModuleGetGlobal(&g, &gbytes, mod,
                    "__cajeta_xpu_spec_count") == 0 && gbytes >= sizeof(int32_t)) {
                e->specCountG = g;
                e->lastSpecCount = -1;
                e->specState = 2;
            } else {
                e->specState = 1;
            }
        }
        if (e->specState == 2 && !(count == 0 && e->lastSpecCount == 0)) {
            g_xpu_cuda.cuMemcpyHtoD(e->specCountG, &count, sizeof(int32_t));
            e->lastSpecCount = count;
            specWrote = 1;
            if (count > 0 && g_xpu_cuda.cuModuleGetGlobal(&g, &gbytes, mod,
                    "__cajeta_xpu_spec_values") == 0) {
                size_t want = (size_t) count * sizeof(int32_t);
                g_xpu_cuda.cuMemcpyHtoD(g, specValues,
                                        want <= gbytes ? want : gbytes);
            }
        }
    }
    // A kernel whose native loads or stores may take the per-element placement form
    // carries a flag the form sets; it is found once per module and read at exit.
    if (mod && e->placeState == 0 && g_xpu_cuda.cuModuleGetGlobal) {
        cajeta_cudeviceptr g; size_t gbytes;
        if (g_xpu_cuda.cuModuleGetGlobal(&g, &gbytes, mod, "cajeta_placement_taken") == 0
                && gbytes >= sizeof(int32_t)) {
            e->placeG = g;
            e->placeState = 2;
            __cajeta_atexit_push(cajeta_xpu_report_placement, e);
        } else {
            e->placeState = 1;
        }
    }
    // A kernel built with checked `align:` statements carries a fault record:
    // zero it, launch directly (never queued), and read it back after the
    // launch (kernel-load-alignment spec 4.1). A checked build pays a sync.
    int alignChecked = 0;
    if (mod && g_xpu_cuda.cuModuleGetGlobal && g_xpu_cuda.cuMemcpyHtoD
            && g_xpu_cuda.cuMemcpyDtoH && g_xpu_cuda.cuStreamSynchronize) {
        if (e->alignState == 0) {
            cajeta_cudeviceptr g; size_t gbytes;
            if (g_xpu_cuda.cuModuleGetGlobal(&g, &gbytes, mod, "__cajeta_xpu_align_fault") == 0
                    && gbytes >= 2 * sizeof(int64_t)) {
                e->alignFaultG = g;
                e->alignState = 2;
            } else {
                e->alignState = 1;
            }
        }
        if (e->alignState == 2) {
            const int64_t zero[2] = {0, 0};
            alignChecked = g_xpu_cuda.cuMemcpyHtoD(e->alignFaultG, zero, sizeof zero) == 0;
        }
    }
    // A deferred stream queues the launch here: every argument is copied by
    // value, so the launch site's frame can go. What cannot be queued (a
    // translated argument, a specialization written above, a kernel whose
    // argument sizes are unknown) submits the stream's queue first and goes
    // directly, so the stream's order stays the order of the launch calls.
    {
        void* st = (void*) (intptr_t) streamHandle;
        if (caj_defer_wants(st)) {
            if (kres->queueable && !kres->needsXlat && !kres->hasAccel && !specWrote
                    && !alignChecked && argv) {
                const unsigned grid[3] = { (unsigned) gridX, (unsigned) gridY, (unsigned) gridZ };
                const unsigned block[3] = { (unsigned) blockX, (unsigned) blockY, (unsigned) blockZ };
                if (caj_defer_enqueue(st, kres, fn, kernelName, grid, block,
                                      (unsigned) sharedBytes, (void**) argv))
                    return;
            }
            caj_defer_flush_stream(st);
        } else if (__atomic_load_n(&g_defer_pending, __ATOMIC_RELAXED)) {
            caj_defer_flush_stream(st);   // deferral was just turned off under a queue
        }
    }
    // Per-launch kernarg translation: TEXTURE → a CUtexObject built from the record
    // + the bound Sampler's modes; IMAGE → a CUsurfObject; BUFFER_ARRAY → a device
    // copy of the host [count, h…] array, passed as &devPtr. Others pass through.
    void** useArgv = (void**) argv;
    void* subArgv[64];
    void* bufArrVals[8];
    cajeta_cudeviceptr bufArrDev[8];
    int nbufarr = 0;
    unsigned long long texObjs[8]; void* texObjVals[8]; int ntex = 0;
    unsigned long long surfObjs[8]; void* surfObjVals[8]; int nsurf = 0;
    // AS PODs substituted for the software-floor fallback. Layout {i64 handle, u32
    // count, i32 impl} = 16 bytes, matching the struct the cubin reads by value.
    struct { int64_t handle; uint32_t count; int32_t impl; } asPods[8];
    int nas = 0;
    if (kres->needsXlat || kres->hasAccel) {
        struct cajeta_kparams* kpa = kres->kp;
        if (kpa && kpa->count > 0 && kpa->count <= 64) {
            int hasXlat = 0;
            for (int i = 0; i < kpa->count; ++i) {
                if (kpa->kind[i] == CAJETA_KP_BUFFER_ARRAY ||
                    kpa->kind[i] == CAJETA_KP_TEXTURE ||
                    kpa->kind[i] == CAJETA_KP_IMAGE) {
                    hasXlat = 1;
                } else if (kpa->kind[i] == CAJETA_KP_ACCEL && ((void**) argv)[i] &&
                           ((const int32_t*) ((void**) argv)[i])[3]
                               != CAJ_AS_IMPL_SOFTWARE_BVH) {
                    hasXlat = 1;
                }
            }
            if (hasXlat) {
                int32_t filterMode = CAJ_CU_TR_FILTER_MODE_LINEAR, addressMode = 0;
                for (int i = 0; i < kpa->count; ++i)
                    if (kpa->kind[i] == CAJETA_KP_SAMPLER) {
                        const int32_t* modes = (const int32_t*) ((void**) argv)[i];
                        filterMode = modes[0]; addressMode = modes[1];
                        break;
                    }
                int ok = 1;
                for (int i = 0; i < kpa->count; ++i) {
                    subArgv[i] = ((void**) argv)[i];
                    if (kpa->kind[i] == CAJETA_KP_TEXTURE) {
                        if (ntex >= 8) { ok = 0; break; }
                        int64_t rec = *(int64_t*) ((void**) argv)[i];
                        unsigned long long obj =
                            cajeta_xpu_cuda_make_texobj(rec, filterMode, addressMode);
                        if (!obj) {
                            fprintf(stderr, "cajeta.xpu: CUDA texture-object creation "
                                    "failed for '%s'; not launching\n", kernelName);
                            ok = 0; break;
                        }
                        texObjs[ntex] = obj;
                        texObjVals[ntex] = (void*) (intptr_t) obj;
                        subArgv[i] = &texObjVals[ntex];
                        ++ntex;
                    } else if (kpa->kind[i] == CAJETA_KP_IMAGE) {
                        if (nsurf >= 8) { ok = 0; break; }
                        int64_t rec = *(int64_t*) ((void**) argv)[i];
                        unsigned long long obj = cajeta_xpu_cuda_make_surfobj(rec);
                        if (!obj) {
                            fprintf(stderr, "cajeta.xpu: CUDA surface-object creation "
                                    "failed for '%s'; not launching\n", kernelName);
                            ok = 0; break;
                        }
                        surfObjs[nsurf] = obj;
                        surfObjVals[nsurf] = (void*) (intptr_t) obj;
                        subArgv[i] = &surfObjVals[nsurf];
                        ++nsurf;
                    } else if (kpa->kind[i] == CAJETA_KP_BUFFER_ARRAY) {
                        if (nbufarr >= 8) {
                            fprintf(stderr, "cajeta.xpu: CUDA kernel '%s' uses more than "
                                    "8 bindless buffer arrays; not launching\n",
                                    kernelName);
                            ok = 0; break;
                        }
                        const int64_t* hostArr = (const int64_t*) ((void**) argv)[i];
                        int64_t cnt = hostArr ? hostArr[0] : -1;
                        if (cnt < 0 || cnt > 16) {   // 16 = kMaxBindlessBuffers
                            fprintf(stderr, "cajeta.xpu: CUDA kernel '%s' bindless "
                                    "buffer-array count %lld out of range; not "
                                    "launching\n", kernelName, (long long) cnt);
                            ok = 0; break;
                        }
                        size_t bytes = (size_t) (cnt + 1) * sizeof(int64_t);
                        cajeta_cudeviceptr dev = 0;
                        if (g_xpu_cuda.cuMemAlloc(&dev, bytes) != 0 || !dev) {
                            fprintf(stderr, "cajeta.xpu: CUDA bindless buffer-array "
                                    "device alloc failed for '%s'; not launching\n",
                                    kernelName);
                            ok = 0; break;
                        }
                        if (g_xpu_cuda.cuMemcpyHtoD(dev, hostArr, bytes) != 0) {
                            g_xpu_cuda.cuMemFree(dev);
                            fprintf(stderr, "cajeta.xpu: CUDA bindless buffer-array "
                                    "upload failed for '%s'; not launching\n",
                                    kernelName);
                            ok = 0; break;
                        }
                        bufArrDev[nbufarr] = dev;
                        bufArrVals[nbufarr] = (void*) (intptr_t) dev;
                        subArgv[i] = &bufArrVals[nbufarr];
                        ++nbufarr;
                    } else if (kpa->kind[i] == CAJETA_KP_ACCEL) {
                        // Field 0 is read as the BVH-blob pointer: point at the floor.
                        int32_t asImpl = ((const int32_t*) ((void**) argv)[i])[3];
                        if (asImpl != CAJ_AS_IMPL_SOFTWARE_BVH) {
                            if (nas >= 8) { ok = 0; break; }
                            int64_t primary = *(int64_t*) ((void**) argv)[i];
                            int32_t sImpl = 0; int64_t sHandle = 0;
                            if (!caj_as_sec_lookup(primary, &sImpl, &sHandle) ||
                                sImpl != CAJ_AS_IMPL_SOFTWARE_BVH || !sHandle) {
                                fprintf(stderr, "cajeta.xpu: ray-query kernel '%s' takes "
                                    "the software path but its AccelerationStructure "
                                    "carries no software-BVH floor (impl %d); not "
                                    "launching (forced =optix with an unsupported "
                                    "shape?)\n", kernelName, asImpl);
                                ok = 0; break;
                            }
                            asPods[nas].handle = sHandle;
                            asPods[nas].count  = ((const uint32_t*) ((void**) argv)[i])[2];
                            asPods[nas].impl   = CAJ_AS_IMPL_SOFTWARE_BVH;
                            subArgv[i] = &asPods[nas];
                            ++nas;
                        }
                    }
                }
                if (!ok) {
                    cajeta_xpu_note_launch_failure();
                    for (int j = 0; j < nbufarr; ++j) g_xpu_cuda.cuMemFree(bufArrDev[j]);
                    for (int j = 0; j < ntex; ++j)
                        g_xpu_cuda.cuTexObjectDestroy(texObjs[j]);
                    for (int j = 0; j < nsurf; ++j)
                        g_xpu_cuda.cuSurfObjectDestroy(surfObjs[j]);
                    return;
                }
                useArgv = subArgv;
            }
        }
    }
    // The EVENT-tier bracket sits on the launch's OWN stream and never waits.
    caj_cuda_bracket_drain();
    const int profSlot = caj_cuda_bracket_begin(
        __cajeta_prof_cuda_current_launch(), (void*) (intptr_t) streamHandle);
    const int64_t profT0 = caj_drv_prof() ? caj_drv_prof_now() : 0;
    int launchRc = 0;
    if (!caj_xpu_test_rejected(&launchRc))
        launchRc = g_xpu_cuda.cuLaunchKernel(
            fn, (unsigned) gridX, (unsigned) gridY, (unsigned) gridZ,
            (unsigned) blockX, (unsigned) blockY, (unsigned) blockZ,
            (unsigned) sharedBytes, /*stream=*/(void*) (intptr_t) streamHandle,
            useArgv, /*extra=*/NULL);
    if (profT0) caj_drv_prof_add(CAJ_DP_cuLaunchKernel, profT0);
    caj_cuda_bracket_end(profSlot, (void*) (intptr_t) streamHandle);
    // Sync before freeing: the launch is async and still reads these resources.
    if (nbufarr > 0 || ntex > 0 || nsurf > 0) {
        g_xpu_cuda.cuCtxSynchronize();
        for (int j = 0; j < nbufarr; ++j) g_xpu_cuda.cuMemFree(bufArrDev[j]);
        for (int j = 0; j < ntex; ++j) g_xpu_cuda.cuTexObjectDestroy(texObjs[j]);
        for (int j = 0; j < nsurf; ++j) g_xpu_cuda.cuSurfObjectDestroy(surfObjs[j]);
    }
    if (launchRc != 0) {
        cajeta_xpu_note_launch_rejected(kernelName, CAJ_XPU_CUDA, launchRc);
        fprintf(stderr, "cajeta.xpu: cuLaunchKernel('%s') failed (%d)\n",
                kernelName, launchRc);
    } else if (alignChecked) {
        int64_t rec[2] = {0, 0};
        if (g_xpu_cuda.cuStreamSynchronize((void*) (intptr_t) streamHandle) == 0
                && g_xpu_cuda.cuMemcpyDtoH(rec, e->alignFaultG, sizeof rec) == 0)
            cajeta_xpu_note_align_fault(kernelName, CAJ_XPU_CUDA, rec[0], rec[1]);
    }
}

// What a HIP launch site's kernel name resolves to, kept until the next registration.
struct caj_hip_res {
    const char* key;                 // the launch site's name pointer
    char name[232];                  // ... and what it pointed at, verified per hit
    unsigned gen;                    // g_xpu_registry_gen when filled
    struct cajeta_xpu_module* e;
    struct cajeta_kparams* kp;
    void* mod;                       // the loaded module the globals below were read from
    void* specCount;                 // its __cajeta_xpu_spec_count, or NULL
    void* specValues;                // its __cajeta_xpu_spec_values, or NULL
    size_t specValuesBytes;
    void* alignFault;                // its __cajeta_xpu_align_fault, or NULL
    int boundsMarked;   // the module holds __cajeta_xpu_bounds_checked
};
#define CAJ_HIP_RES_SLOTS 1024   // a power of two
static struct caj_hip_res g_hip_res[CAJ_HIP_RES_SLOTS];

// The record for launch site `name`, its registry lookups made; NULL for a name too long to keep.
// The caller holds g_xpu_cuda_lock.
static struct caj_hip_res* caj_hip_res_locked(const char* name) {
    const size_t len = strlen(name);
    if (len >= sizeof(g_hip_res[0].name)) return NULL;
    uintptr_t h = (uintptr_t) name;
    h ^= h >> 17; h *= (uintptr_t) 0x9E3779B97F4A7C15ull; h ^= h >> 29;
    struct caj_hip_res* r = &g_hip_res[(unsigned) h & (CAJ_HIP_RES_SLOTS - 1)];
    const unsigned gen = g_xpu_registry_gen;
    if (r->key != name || r->gen != gen || memcmp(r->name, name, len + 1) != 0) {
        r->key = name;
        memcpy(r->name, name, len + 1);
        r->gen = gen;
        r->e = cajeta_xpu_find_module(name, CAJ_XPU_HIP);
        r->kp = cajeta_xpu_find_kparams(name);
        r->mod = NULL;
    }
    return r;
}

// HIP launch: mirrors cajeta_xpu_launch_cuda with hip* entry points, over the shared
// module table. Texture/image objects are built here and destroyed after the launch.
// The process's fault record for hip kernels: two words, zero while free, in a page whose bytes from 64 on are
// where a checked kernel sends an access that would pass an end. Such a kernel writes its tag and, in one
// word, the argument and the place, and the next synchronize reads them. The page is pinned host memory where
// the driver has it, which the host reads and clears with no copy; else device memory.
#define CAJ_HIP_BOUNDS_PAGE 4096
static void* g_hip_bounds_record;
static int g_hip_bounds_pinned;
static int g_hip_bounds_launched;

static void* caj_hip_bounds_record(void) {
    void* rec = __atomic_load_n(&g_hip_bounds_record, __ATOMIC_ACQUIRE);
    if (rec) return rec;
    static const int64_t zero[4] = {0, 0, 0, 0};
    pthread_mutex_lock(&g_xpu_cuda_lock);
    rec = g_hip_bounds_record;
    if (!rec) {
        void* fresh = NULL;
        if (g_xpu_hip.hipHostMalloc && g_xpu_hip.hipHostMalloc(&fresh, CAJ_HIP_BOUNDS_PAGE, 0) == 0 && fresh) {
            memset(fresh, 0, CAJ_HIP_BOUNDS_PAGE);
            g_hip_bounds_pinned = 1;
            rec = fresh;
        } else if (g_xpu_hip.hipMalloc && g_xpu_hip.hipMemcpyHtoD && g_xpu_hip.hipMalloc(&fresh, CAJ_HIP_BOUNDS_PAGE) == 0
                   && fresh && g_xpu_hip.hipMemcpyHtoD(fresh, zero, sizeof zero) == 0) {
            rec = fresh;
        }
        if (rec) __atomic_store_n(&g_hip_bounds_record, rec, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    return rec;
}

static void caj_hip_bounds_poll(void) {
    void* rec = __atomic_load_n(&g_hip_bounds_record, __ATOMIC_ACQUIRE);
    if (!rec || !__atomic_exchange_n(&g_hip_bounds_launched, 0, __ATOMIC_ACQ_REL)) return;
    static const int64_t zero[4] = {0, 0, 0, 0};
    int64_t got[4] = {0, 0, 0, 0};
    if (g_hip_bounds_pinned) {
        if (__atomic_load_n((int64_t*) rec, __ATOMIC_ACQUIRE) == 0) return;
    } else if (g_xpu_hip.hipMemcpyDtoH(got, rec, sizeof got) != 0 || got[0] == 0) {
        return;
    }
    // Another stream's kernel may be between the tag and the rest: let the device finish, then read.
    g_xpu_hip.hipDeviceSynchronize();
    if (g_hip_bounds_pinned) {
        memcpy(got, rec, sizeof got);
        memset(rec, 0, sizeof zero);
    } else {
        g_xpu_hip.hipMemcpyDtoH(got, rec, sizeof got);
        g_xpu_hip.hipMemcpyHtoD(rec, zero, sizeof zero);
    }
    char name[256] = "?";
    pthread_mutex_lock(&g_xpu_cuda_lock);
    for (int i = 0; i < g_xpu_kparam_count; ++i)
        if (CAJ_KPARAMS(i)->boundsTag == got[0]) {
            memcpy(name, CAJ_KPARAMS(i)->name, sizeof name);
            break;
        }
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    // A device kernel says only that it would have passed an end, not of what: -3.
    caj_device_bounds_raise(name, CAJ_XPU_HIP, -3, 0);
    fprintf(stderr, "cajeta.xpu: kernel '%s' on hip would have passed the end of a buffer or of its own memory; the "
            "access was not made\n", name);
}

static void cajeta_xpu_launch_hip(const char* kernelName,
                                  int32_t gridX, int32_t gridY, int32_t gridZ,
                                  int32_t blockX, int32_t blockY, int32_t blockZ,
                                  uint32_t sharedBytes, void* argvv,
                                  int64_t streamHandle,
                                  int32_t specCount, const int32_t* specValues) {
    pthread_mutex_lock(&g_xpu_cuda_lock);
    struct caj_hip_res* site = caj_hip_res_locked(kernelName);
    struct cajeta_xpu_module* e = site ? site->e : cajeta_xpu_find_module(kernelName, CAJ_XPU_HIP);
    if (e) {
        if (!e->module) {
            if (g_xpu_hip.hipModuleLoadData(&e->module, e->image) != 0)
                e->module = NULL;
        }
        if (e->module && !e->function) {
            if (g_xpu_hip.hipModuleGetFunction(&e->function, e->module,
                                               kernelName) != 0)
                e->function = NULL;
        }
    }
    void* fn = e ? e->function : NULL;
    void* mod = e ? e->module : NULL;
    // The module's spec and fault globals, read once a site and a loaded module.
    void* specCountG = NULL;
    void* specValuesG = NULL;
    size_t specValuesBytes = 0;
    void* alignFaultG = NULL;
    int marked = 0;   // the module was built with bounds checks
    if (mod && g_xpu_hip.hipModuleGetGlobal) {
        if (site && site->mod == mod) {
            marked = site->boundsMarked;
            specCountG = site->specCount;
            specValuesG = site->specValues;
            specValuesBytes = site->specValuesBytes;
            alignFaultG = site->alignFault;
        } else {
            void* g; size_t gbytes;
            if (g_xpu_hip.hipModuleGetGlobal(&g, &gbytes, mod, "__cajeta_xpu_spec_count") == 0
                    && gbytes >= sizeof(int32_t)) {
                specCountG = g;
                if (g_xpu_hip.hipModuleGetGlobal(&g, &gbytes, mod, "__cajeta_xpu_spec_values") == 0) {
                    specValuesG = g;
                    specValuesBytes = gbytes;
                }
            }
            if (g_xpu_hip.hipModuleGetGlobal(&g, &gbytes, mod, "__cajeta_xpu_align_fault") == 0
                    && gbytes >= 2 * sizeof(int64_t))
                alignFaultG = g;
            marked = g_xpu_hip.hipModuleGetGlobal(&g, &gbytes, mod, "__cajeta_xpu_bounds_checked") == 0;
            if (site) {
                site->mod = mod;
                site->boundsMarked = marked;
                site->specCount = specCountG;
                site->specValues = specValuesG;
                site->specValuesBytes = specValuesBytes;
                site->alignFault = alignFaultG;
            }
        }
    }
    struct cajeta_kparams* siteKp = site ? site->kp : NULL;
    const int haveSite = site != NULL;
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    // Spec override: count 0 clears a prior launch; an absent symbol means none.
    if (specCountG && g_xpu_hip.hipMemcpyHtoD) {
        int32_t count = (specCount > 0 && specValues) ? specCount : 0;
        if (count > 60) count = 60;
        g_xpu_hip.hipMemcpyHtoD(specCountG, &count, sizeof(int32_t));
        if (count > 0 && specValuesG) {
            size_t want = (size_t) count * sizeof(int32_t);
            g_xpu_hip.hipMemcpyHtoD(specValuesG, specValues,
                                    want <= specValuesBytes ? want : specValuesBytes);
        }
    }
    // The fault record of a checked `align:` build, as on CUDA.
    void* alignFaultHip = NULL;
    if (alignFaultG && g_xpu_hip.hipMemcpyHtoD && g_xpu_hip.hipMemcpyDtoH && g_xpu_hip.hipStreamSynchronize) {
        const int64_t zero[2] = {0, 0};
        if (g_xpu_hip.hipMemcpyHtoD(alignFaultG, (void*) zero, sizeof zero) == 0) alignFaultHip = alignFaultG;
    }
    if (!fn) {
        cajeta_xpu_note_launch_refusal(kernelName, CAJ_XPU_HIP);
        fprintf(stderr, "cajeta.xpu: no registered kernel '%s' to launch\n",
                kernelName);
        return;
    }
    void** argv = (void**) argvv;

    // Texture2D binds as a sampled texture object, Image2D as a writable surface one;
    // both reach the kernel as a ptr-addrspace(4) kernarg, so &objVal fills the slot.
    void** useArgv = argv;
    void* subArgv[64];
    void* texObjVals[8];
    int64_t texObjs[8];
    int texObjEmu[8] = {0};   // 1 = emulated mip blob (owned by record; don't destroy)
    int ntex = 0;
    void* surfObjVals[8];
    int64_t surfObjs[8];
    int nsurf = 0;
    void* bufArrVals[8];   // bindless device-array pointer values (&slot stays stable)
    void* bufArrDev[8];    // device copies of [count, h…] to free after the launch
    int nbufarr = 0;
    int launchOk = 1;
    struct cajeta_kparams* kp = haveSite ? siteKp : cajeta_xpu_find_kparams(kernelName);
    if (kp && kp->count > 0 && kp->count <= 64) {
        int hasTex = 0, hasImg = 0, hasBufArr = 0;
        for (int i = 0; i < kp->count; ++i) {
            if (kp->kind[i] == CAJETA_KP_TEXTURE) hasTex = 1;
            else if (kp->kind[i] == CAJETA_KP_IMAGE) hasImg = 1;
            else if (kp->kind[i] == CAJETA_KP_BUFFER_ARRAY) hasBufArr = 1;
        }
        if (hasTex || hasImg || hasBufArr) {
            int32_t filterMode = CAJ_HIP_FILTER_LINEAR, addressMode = 0;
            for (int i = 0; i < kp->count; ++i)
                if (kp->kind[i] == CAJETA_KP_SAMPLER) {
                    const int32_t* modes = (const int32_t*) argv[i];
                    filterMode = modes[0]; addressMode = modes[1];
                    break;
                }
            for (int i = 0; i < kp->count; ++i) {
                subArgv[i] = argv[i];
                if (kp->kind[i] == CAJETA_KP_TEXTURE) {
                    if (ntex >= 8) {
                        fprintf(stderr, "cajeta.xpu: HIP kernel '%s' uses more than "
                                "8 textures (unsupported); not launching\n", kernelName);
                        launchOk = 0; break;
                    }
                    int64_t rec = *(int64_t*) argv[i];   // texture-record handle
                    int64_t obj = cajeta_xpu_hip_make_texobj(rec, filterMode,
                                                             addressMode);
                    if (!obj) {
                        fprintf(stderr, "cajeta.xpu: HIP texture-object creation "
                                "failed for kernel '%s'; not launching\n", kernelName);
                        launchOk = 0; break;
                    }
                    texObjs[ntex] = obj;
                    texObjEmu[ntex] =
                        ((struct cajeta_hip_tex*) (intptr_t) rec)->emulated;
                    texObjVals[ntex] = (void*) (intptr_t) obj;
                    subArgv[i] = &texObjVals[ntex];      // arg = the texObj ptr
                    ++ntex;
                } else if (kp->kind[i] == CAJETA_KP_IMAGE) {
                    if (nsurf >= 8) {
                        fprintf(stderr, "cajeta.xpu: HIP kernel '%s' uses more than "
                                "8 storage images (unsupported); not launching\n",
                                kernelName);
                        launchOk = 0; break;
                    }
                    int64_t rec = *(int64_t*) argv[i];   // image-record handle
                    int64_t obj = cajeta_xpu_hip_make_surfobj(rec);
                    if (!obj) {
                        fprintf(stderr, "cajeta.xpu: HIP surface-object creation "
                                "failed for kernel '%s'; not launching\n", kernelName);
                        launchOk = 0; break;
                    }
                    surfObjs[nsurf] = obj;
                    surfObjVals[nsurf] = (void*) (intptr_t) obj;
                    subArgv[i] = &surfObjVals[nsurf];    // arg = the surfObj ptr
                    ++nsurf;
                } else if (kp->kind[i] == CAJETA_KP_BUFFER_ARRAY) {
                    // argv[i] is the HOST [i64 count, i64 h0 …] array; the kernel
                    // flat-loads device addresses out of a device copy of it.
                    if (nbufarr >= 8) {
                        fprintf(stderr, "cajeta.xpu: HIP kernel '%s' uses more than "
                                "8 bindless buffer arrays (unsupported); not "
                                "launching\n", kernelName);
                        launchOk = 0; break;
                    }
                    const int64_t* hostArr = (const int64_t*) argv[i];
                    int64_t cnt = hostArr ? hostArr[0] : -1;
                    if (cnt < 0 || cnt > 16) {   // 16 = kMaxBindlessBuffers (host cap)
                        fprintf(stderr, "cajeta.xpu: HIP kernel '%s' bindless buffer-"
                                "array count %lld out of range; not launching\n",
                                kernelName, (long long) cnt);
                        launchOk = 0; break;
                    }
                    size_t bytes = (size_t) (cnt + 1) * sizeof(int64_t);
                    void* dev = NULL;
                    if (g_xpu_hip.hipMalloc(&dev, bytes) != 0 || !dev) {
                        fprintf(stderr, "cajeta.xpu: HIP bindless buffer-array device "
                                "alloc failed for kernel '%s'; not launching\n",
                                kernelName);
                        launchOk = 0; break;
                    }
                    if (g_xpu_hip.hipMemcpyHtoD(dev, hostArr, bytes) != 0) {
                        g_xpu_hip.hipFree(dev);
                        fprintf(stderr, "cajeta.xpu: HIP bindless buffer-array upload "
                                "failed for kernel '%s'; not launching\n", kernelName);
                        launchOk = 0; break;
                    }
                    bufArrDev[nbufarr] = dev;
                    bufArrVals[nbufarr] = dev;           // the device-array address
                    subArgv[i] = &bufArrVals[nbufarr];   // kernarg = &devPtr
                    ++nbufarr;
                }
            }
            useArgv = subArgv;
        }
    }

    // A checked kernel: its buffers' bytes, the fault record and its tag follow its own arguments.
    void* boundArgv[64 + 64 + 2];
    int64_t boundBytes[64];
    void* boundRecord = NULL;
    int64_t boundTag = 0;
    const int own = kp ? kp->boundsOwn[CAJ_XPU_HIP] : 0;
    if (launchOk && marked && (own <= 0 || own > 64)) {
        fprintf(stderr, "cajeta.xpu: '%s' was built with bounds checks and is registered without them; it is not "
                "launched\n", kernelName);
        launchOk = 0;
    }
    // What the checked kernel showed of its own arrays when it was built rests on its block's size.
    const int64_t items = (int64_t) blockX * blockY * blockZ;
    if (launchOk && marked && kp->boundsMost[CAJ_XPU_HIP] > 0 && items > kp->boundsMost[CAJ_XPU_HIP]) {
        caj_device_bounds_raise(kernelName, CAJ_XPU_HIP, -2, items);
        launchOk = 0;
    }
    if (launchOk && marked) {
        const int64_t* bytes = argvv == (void*) g_cpu_lengths_argv ? g_cpu_lengths_mine : NULL;
        g_cpu_lengths_argv = NULL;
        boundRecord = caj_hip_bounds_record();
        if (!boundRecord) {
            fprintf(stderr, "cajeta.xpu: no device memory for the bounds fault record; '%s' is not launched\n", kernelName);
            launchOk = 0;
        } else {
            int n = 0, k = 0;
            for (int i = 0; i < own; ++i) boundArgv[n++] = useArgv[i];
            for (int i = 0; i < own; ++i)
                if ((kp->boundsMask[CAJ_XPU_HIP] >> i) & 1) {
                    boundBytes[k] = bytes ? bytes[i] : INT64_MAX;
                    boundArgv[n++] = &boundBytes[k++];
                }
            boundTag = kp->boundsTag;
            boundArgv[n++] = &boundRecord;
            boundArgv[n++] = &boundTag;
            useArgv = boundArgv;
            __atomic_store_n(&g_hip_bounds_launched, 1, __ATOMIC_RELEASE);
        }
    }

    if (!launchOk) {
        cajeta_xpu_note_launch_failure();
    } else {
        int launchRc = 0;
        if (!caj_xpu_test_rejected(&launchRc))
            launchRc = g_xpu_hip.hipModuleLaunchKernel(fn, (unsigned) gridX, (unsigned) gridY,
                                        (unsigned) gridZ, (unsigned) blockX,
                                        (unsigned) blockY, (unsigned) blockZ,
                                        (unsigned) sharedBytes,
                                        /*stream=*/(void*) (intptr_t) streamHandle,
                                        useArgv, /*extra=*/NULL);
        if (launchRc != 0) {
            cajeta_xpu_note_launch_rejected(kernelName, CAJ_XPU_HIP, launchRc);
            fprintf(stderr, "cajeta.xpu: hipModuleLaunchKernel('%s') failed (%d)\n",
                    kernelName, launchRc);
            launchOk = 0;
        }
    }
    if (launchOk && alignFaultHip) {
        int64_t rec[2] = {0, 0};
        if (g_xpu_hip.hipStreamSynchronize((void*) (intptr_t) streamHandle) == 0
                && g_xpu_hip.hipMemcpyDtoH(rec, alignFaultHip, sizeof rec) == 0)
            cajeta_xpu_note_align_fault(kernelName, CAJ_XPU_HIP, rec[0], rec[1]);
    }
    if (ntex > 0 || nsurf > 0 || nbufarr > 0) {
        if (launchOk)
            g_xpu_hip.hipDeviceSynchronize();   // finish before freeing resources
        for (int i = 0; i < ntex; ++i)          // also frees objs made before a skip
            if (texObjs[i] && !texObjEmu[i] && g_xpu_hip.hipDestroyTextureObject)
                g_xpu_hip.hipDestroyTextureObject((void*) (intptr_t) texObjs[i]);
        for (int i = 0; i < nsurf; ++i)
            if (surfObjs[i] && g_xpu_hip.hipDestroySurfaceObject)
                g_xpu_hip.hipDestroySurfaceObject((void*) (intptr_t) surfObjs[i]);
        for (int i = 0; i < nbufarr; ++i)       // free the device handle-array copies
            if (bufArrDev[i] && g_xpu_hip.hipFree)
                g_xpu_hip.hipFree(bufArrDev[i]);
    }
}

static int32_t caj_vk_last_virtual = 0;

// Whether a SPIR-V module declares a descriptor at `binding` (OpDecorate
// Binding): a checked `align:` build's fault record sits at the first binding
// after the kernel's own (kernel-load-alignment 5.2.2).
static int caj_vk_declares_binding(const void* spirv, uint64_t len, uint32_t binding) {
    const uint32_t* w = (const uint32_t*) spirv;
    const uint64_t nw = len / 4;
    for (uint64_t i = 5; i < nw;) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xFFFF;
        if (wc == 0) return 0;
        if (op == 71 && wc >= 4 && w[i + 2] == 33 && w[i + 3] == binding) return 1;
        if (op == 54) return 0;   // OpFunction: decorations are all before it
        i += wc;
    }
    return 0;
}

// caj_vk_declares_binding, asked once per (image, binding): a launch must not
// rescan its module. Open addressing on the image pointer; a full table just
// rescans.
static struct { const void* spirv; uint32_t binding; int has; } g_vk_binding_seen[1024];
static pthread_mutex_t g_vk_binding_seen_mu = PTHREAD_MUTEX_INITIALIZER;
static int caj_vk_has_fault_binding(const void* spirv, uint64_t len, uint32_t binding) {
    uint32_t h = (uint32_t) (((uintptr_t) spirv >> 4) * 2654435761u) & 1023u;
    pthread_mutex_lock(&g_vk_binding_seen_mu);
    for (uint32_t k = 0; k < 1024; ++k, h = (h + 1) & 1023u) {
        if (g_vk_binding_seen[h].spirv == spirv && g_vk_binding_seen[h].binding == binding) {
            int has = g_vk_binding_seen[h].has;
            pthread_mutex_unlock(&g_vk_binding_seen_mu);
            return has;
        }
        if (!g_vk_binding_seen[h].spirv) {
            int has = caj_vk_declares_binding(spirv, len, binding);
            g_vk_binding_seen[h].spirv = spirv;
            g_vk_binding_seen[h].binding = binding;
            g_vk_binding_seen[h].has = has;
            pthread_mutex_unlock(&g_vk_binding_seen_mu);
            return has;
        }
    }
    pthread_mutex_unlock(&g_vk_binding_seen_mu);
    return caj_vk_declares_binding(spirv, len, binding);
}

void cajeta_xpu_rung_note(const char* name, const char* rung);
int64_t __cajeta_xpu_launch_failures(void);

// The runtime's own fault-record buffer for Vulkan, made once, host-mapped.
static int64_t g_vk_align_fault;

// True the first time `kernel` is named by a rung note in this process; past 64 kernels, false (their rung-row
// lines at exit name them).
static int cajeta_xpu_first_rung_note(const char* kernel) {
    static char seen[64][128];
    static int nseen = 0;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    int first = 1;
    pthread_mutex_lock(&mu);
    for (int i = 0; i < nseen; ++i)
        if (strncmp(seen[i], kernel, sizeof(seen[i]) - 1) == 0) { first = 0; break; }
    if (first && nseen < 64) {
        strncpy(seen[nseen], kernel, sizeof(seen[nseen]) - 1);
        seen[nseen][sizeof(seen[nseen]) - 1] = '\0';
        ++nseen;
    } else if (first) {
        first = 0;
    }
    pthread_mutex_unlock(&mu);
    return first;
}

// The subgroup width a virtual wave of `w` runs over: 2w when the device can pin it (one lane
// per invocation), else the widest it can pin below `w`, else the width it always runs.
static uint32_t caj_vk_virtual_width(uint32_t w) {
    if (!g_xpu_vk.sizeCtlFeature) return g_xpu_vk.defaultSubgroupSize;
    uint32_t lo = g_xpu_vk.minSubgroupSize, hi = g_xpu_vk.maxSubgroupSize;
    if (w * 2u >= lo && w * 2u <= hi) return w * 2u;
    for (uint32_t s = w / 2u; s >= 8u; s /= 2u)
        if (s >= lo && s <= hi) return s;
    return g_xpu_vk.defaultSubgroupSize;
}

// The subgroup width the last Vulkan launch ran a virtual wave over, 0 when it ran natively.
int32_t __cajeta_xpu_vk_last_virtual_subgroup(void) {
    return __atomic_load_n(&caj_vk_last_virtual, __ATOMIC_ACQUIRE);
}

// A Vulkan kernel's rung on the open device (gpu-kernel-parity 14.2.1); 0 is unresolved.
enum { CAJ_VK_RUNG_NATIVE = 1, CAJ_VK_RUNG_D2, CAJ_VK_RUNG_PT, CAJ_VK_RUNG_F2, CAJ_VK_RUNG_NEEDS32,
       CAJ_VK_RUNG_NONE };

// Whether `name`'s variant `suffix` is registered for Vulkan with every capability this device has.
static struct cajeta_xpu_module* caj_vk_runnable_variant_locked(const char* name, const char* suffix) {
    char vn[300];
    snprintf(vn, sizeof(vn), "%s%s", name, suffix);
    struct cajeta_xpu_module* v = cajeta_xpu_find_module(vn, CAJ_XPU_VULKAN);
    const char* lacks = NULL;
    if (!v || !v->image || v->len < 4
            || __cajeta_xpu_vk_spv_missing_capability((const uint32_t*) v->image, (size_t) (v->len / 4),
                                                      g_xpu_vk.caps, &lacks))
        return NULL;
    return v;
}

// Resolves `e`'s rung from the device's capabilities and the variants the compiler built. Caller holds the lock.
static int caj_vk_rung_locked(struct cajeta_xpu_module* e) {
    if (e->vkRung) return e->vkRung;
    struct cajeta_xpu_module* pe = NULL;
    const char* capName = NULL;
    uint32_t miss = e->image && e->len >= 4
        ? __cajeta_xpu_vk_spv_missing_capability((const uint32_t*) e->image, (size_t) (e->len / 4),
                                                 g_xpu_vk.caps, &capName)
        : 0;
    if (!miss)
        e->vkRung = (g_xpu_vk.caps & CAJ_VK_CAP_MIXEDDOT) && caj_vk_runnable_variant_locked(e->name, "$d2")
            ? CAJ_VK_RUNG_D2 : CAJ_VK_RUNG_NATIVE;
    else if ((pe = caj_vk_runnable_variant_locked(e->name, "$pt")))
        e->vkRung = caj_vk_pt_layout(caj_vk_pt_floor(pe->image, pe->len), NULL)
            ? CAJ_VK_RUNG_PT : CAJ_VK_RUNG_NEEDS32;
    else if (caj_vk_runnable_variant_locked(e->name, "$f2"))
        e->vkRung = CAJ_VK_RUNG_F2;
    else
        e->vkRung = CAJ_VK_RUNG_NONE;
    return e->vkRung;
}

// Whether a registered Vulkan name is a kernel a launch starts from (no rung suffix, or a "$sw" one).
static int caj_vk_rung_base(const char* name) {
    const char* d = strrchr(name, '$');
    return !d || strcmp(d, "$sw") == 0;
}

static int caj_record_wave_locked(const char* name, int backend);

// The rung `e` reports when its wave decides it: "$v<N>" (the launcher's first choice) when the device cannot run
// the wave and that variant exists, "refused" when it does not; 0 with `out` empty when the wave runs.
static int caj_vk_virtual_rung_locked(const struct cajeta_xpu_module* e, char* out, size_t outLen) {
    out[0] = '\0';
    int wave = caj_record_wave_locked(e->name, CAJ_XPU_VULKAN);
    if (wave < 2 || caj_vk_wave_runnable((uint32_t) wave)) return 0;
    uint32_t sg = caj_vk_virtual_width((uint32_t) wave);
    char vn[300];
    snprintf(vn, sizeof(vn), "%s$v%u", e->name, sg);
    const struct cajeta_xpu_module* v = sg >= 4 && sg != (uint32_t) wave ? cajeta_xpu_find_module(vn, CAJ_XPU_VULKAN)
                                                                         : NULL;
    if (v && v->image && v->len >= 4) snprintf(out, outLen, "$v%u", sg);
    else snprintf(out, outLen, "refused");
    return 1;
}

static const char* caj_vk_rung_name(int rung) {
    switch (rung) {
        case CAJ_VK_RUNG_NATIVE: return "native";
        case CAJ_VK_RUNG_D2:     return "$d2";
        case CAJ_VK_RUNG_PT:     return "$pt";
        case CAJ_VK_RUNG_F2:     return "$f2";
        case CAJ_VK_RUNG_NEEDS32:
        case CAJ_VK_RUNG_NONE:   return "refused";
        default:                 return "";
    }
}

// Under CAJETA_XPU_RUNG_REPORT=1, one `rung-pick` line at exit per Vulkan kernel resolved to anything but native.
static void cajeta_xpu_vk_rung_pick_report(void* arg) {
    (void) arg;
    pthread_mutex_lock(&g_xpu_cuda_lock);
    for (int i = 0; i < g_xpu_module_count; ++i) {
        struct cajeta_xpu_module* m = CAJ_MODULE(i);
        if (m->backend != CAJ_XPU_VULKAN || !caj_vk_rung_base(m->name) || !m->image || m->len < 4) continue;
        char vr[16];
        int r = caj_vk_rung_locked(m);
        if (caj_vk_virtual_rung_locked(m, vr, sizeof(vr)))
            fprintf(stderr, "rung-pick\t%s\t%s\n", m->name, vr);
        else if (r != CAJ_VK_RUNG_NATIVE)
            fprintf(stderr, "rung-pick\t%s\t%s\n", m->name, caj_vk_rung_name(r));
    }
    pthread_mutex_unlock(&g_xpu_cuda_lock);
}

// At device open: every registered Vulkan kernel's rung. Caller holds the lock.
static void cajeta_xpu_vk_resolve_rungs_locked(void) {
    for (int i = 0; i < g_xpu_module_count; ++i)
        if (CAJ_MODULE(i)->backend == CAJ_XPU_VULKAN && caj_vk_rung_base(CAJ_MODULE(i)->name)
                && CAJ_MODULE(i)->image && CAJ_MODULE(i)->len >= 4)
            caj_vk_rung_locked(CAJ_MODULE(i));
    static int reportPushed = 0;
    const char* rep = getenv("CAJETA_XPU_RUNG_REPORT");
    if (!reportPushed && rep && rep[0] == '1') {
        reportPushed = 1;
        __cajeta_atexit_push(cajeta_xpu_vk_rung_pick_report, NULL);
    }
}

/** The rung `name` takes on the active Vulkan device ("native", "$d2", "$pt", "$f2", "$v<N>", "refused") into `outArr` (int8[]
 *  payload at +8); 0 when the active backend is not Vulkan or no such kernel is registered. Selects the backend. */
int64_t __cajeta_xpu_kernel_rung(void* nameArr, int64_t len, void* outArr, int64_t cap) {
    if (!nameArr || len <= 0 || len > 255 || !outArr || cap <= 0) return 0;
    char name[256];
    memcpy(name, (const char*) nameArr + 8, (size_t) len);
    name[len] = '\0';
    const char* r = "";
    char vr[16];
    pthread_mutex_lock(&g_xpu_cuda_lock);
    if (cajeta_xpu_select_locked() == CAJ_XPU_VULKAN) {
        cajeta_xpu_vk_resolve_rungs_locked();
        struct cajeta_xpu_module* e = cajeta_xpu_find_module(name, CAJ_XPU_VULKAN);
        if (e && e->image && e->len >= 4)
            r = caj_vk_virtual_rung_locked(e, vr, sizeof(vr)) ? vr : caj_vk_rung_name(caj_vk_rung_locked(e));
    }
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    int64_t n = (int64_t) strlen(r);
    if (n > cap) n = cap;
    memcpy((char*) outArr + 8, r, (size_t) n);
    return n;
}

// What a Vulkan launch site's kernel name resolves to.
struct caj_vk_found {
    struct cajeta_kparams* kp;
    struct cajeta_xpu_module* mod;       // the kernel's own image
    struct cajeta_xpu_module* rungMod;   // its "$pt", "$f2" or "$d2" image, for `rung`
    int rung;                            // the rung `mod` takes on the open device
    int wave;                            // the wave width its manifest declares
};
struct caj_vk_res {
    const char* key;      // the launch site's name pointer
    char name[232];       // ... and what it pointed at, verified per hit
    unsigned gen;         // g_xpu_registry_gen when filled
    uint32_t mgen;        // g_xpu_manifest_gen when filled
    struct caj_vk_found found;
};
#define CAJ_VK_RES_SLOTS 1024   // a power of two
static struct caj_vk_res g_vk_res[CAJ_VK_RES_SLOTS];
static pthread_mutex_t g_vk_res_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_xpu_manifest_gen;

static void caj_vk_found_fill(struct caj_vk_found* f, const char* name) {
    f->kp = cajeta_xpu_find_kparams(name);
    pthread_mutex_lock(&g_xpu_cuda_lock);
    f->mod = cajeta_xpu_find_module(name, CAJ_XPU_VULKAN);
    f->wave = caj_record_wave_locked(name, CAJ_XPU_VULKAN);
    f->rung = f->mod && f->mod->image && f->mod->len >= 4 ? caj_vk_rung_locked(f->mod) : 0;
    f->rungMod = NULL;
    const char* suffix = f->rung == CAJ_VK_RUNG_PT ? "$pt" : f->rung == CAJ_VK_RUNG_F2 ? "$f2"
        : f->rung == CAJ_VK_RUNG_D2 ? "$d2" : NULL;
    if (suffix) {
        char vn[300];
        snprintf(vn, sizeof(vn), "%s%s", name, suffix);
        f->rungMod = cajeta_xpu_find_module(vn, CAJ_XPU_VULKAN);
    }
    pthread_mutex_unlock(&g_xpu_cuda_lock);
}

// What `name` resolves to, kept by launch site until the next registration; a copy, so a later launch cannot change it.
static struct caj_vk_found caj_vk_found_get(const char* name) {
    struct caj_vk_found out;
    const size_t len = strlen(name);
    if (len >= sizeof(g_vk_res[0].name)) {
        caj_vk_found_fill(&out, name);
        return out;
    }
    uintptr_t h = (uintptr_t) name;
    h ^= h >> 17; h *= (uintptr_t) 0x9E3779B97F4A7C15ull; h ^= h >> 29;
    struct caj_vk_res* r = &g_vk_res[(unsigned) h & (CAJ_VK_RES_SLOTS - 1)];
    pthread_mutex_lock(&g_vk_res_lock);
    const unsigned gen = g_xpu_registry_gen;
    const uint32_t mgen = __atomic_load_n(&g_xpu_manifest_gen, __ATOMIC_ACQUIRE);
    if (r->key != name || r->gen != gen || r->mgen != mgen || memcmp(r->name, name, len + 1) != 0) {
        r->key = name;
        memcpy(r->name, name, len + 1);
        r->gen = gen;
        r->mgen = mgen;
        caj_vk_found_fill(&r->found, name);
    }
    out = r->found;
    pthread_mutex_unlock(&g_vk_res_lock);
    return out;
}

// Vulkan launch: translate argv into descriptor bindings — buffers to their storage
// buffers, scalars to transient SSBOs — then dispatch. Vulkan's entry takes no params.
// 32 when the "$pt" rung would refuse `name` for want of a 32-lane wave (no layout reaches its floor, or a tile staged
// through Shared in a block that is not one 32-thread wave below 32 lanes), so it runs as a virtual wave; else 0.
static int caj_vk_pt_needs_wave(const char* name, int rung, int32_t bx, int32_t by, int32_t bz) {
    if (rung == CAJ_VK_RUNG_NEEDS32) return 32;
    if (rung != CAJ_VK_RUNG_PT) return 0;
    char pn[300];
    snprintf(pn, sizeof(pn), "%s$pt", name);
    pthread_mutex_lock(&g_xpu_cuda_lock);
    struct cajeta_xpu_module* pe = cajeta_xpu_find_module(pn, CAJ_XPU_VULKAN);
    const void* img = pe ? pe->image : NULL;
    const uint64_t len = pe ? pe->len : 0;
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    if (!img || len < 4 || !caj_vk_pt_stages_shared(img, len)) return 0;
    const int64_t threads = (int64_t) (bx > 0 ? bx : 1) * (by > 0 ? by : 1) * (bz > 0 ? bz : 1);
    return threads != 32 && caj_vk_pt_layout(caj_vk_pt_floor(img, len), NULL) < 32u ? 32 : 0;
}

static void cajeta_xpu_launch_vulkan(const char* kernelName,
                                     int32_t gridX, int32_t gridY, int32_t gridZ,
                                     int32_t blockX, int32_t blockY, int32_t blockZ,
                                     int32_t sharedBytes, void* argvv,
                                     int32_t specCount, const int32_t* specValues) {
    void** argv = (void**) argvv;
    // kparams are shared across variants, looked up by the base name.
    const struct caj_vk_found found = caj_vk_found_get(kernelName);
    struct cajeta_kparams* kp = found.kp;
    if (!kp || kp->count <= 0 || kp->count > 64) {
        fprintf(stderr,
                "cajeta.xpu: missing/invalid parameter metadata for Vulkan "
                "kernel '%s'\n", kernelName);
        cajeta_xpu_note_launch_refusal(kernelName, CAJ_XPU_VULKAN);
        return;
    }
    const int n = kp->count;

    // A software-BVH AS launches the "<name>$sw" variant, AS bound as a storage buffer.
    int asSoftware = 0;
    for (int i = 0; i < n; ++i) {
        if (kp->kind[i] == CAJETA_KP_ACCEL &&
            ((const int32_t*) argv[i])[3] == CAJ_AS_IMPL_SOFTWARE_BVH) {
            asSoftware = 1;
            break;
        }
    }
    char variantName[300];
    const char* launchName = kernelName;
    if (asSoftware) {
        snprintf(variantName, sizeof(variantName), "%s$sw", kernelName);
        launchName = variantName;
    }

    pthread_mutex_lock(&g_xpu_cuda_lock);
    struct cajeta_xpu_module* e = asSoftware ? cajeta_xpu_find_module(launchName, CAJ_XPU_VULKAN) : found.mod;
    const void* spirv = e ? e->image : NULL;
    uint64_t len = e ? e->len : 0;
    const int rung = e && spirv && len >= 4 ? caj_vk_rung_locked(e) : 0;
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    if (!spirv || len < 4) {
        cajeta_xpu_note_launch_refusal(launchName, CAJ_XPU_VULKAN);
        fprintf(stderr,
                "cajeta.xpu: no registered SPIR-V kernel '%s' to launch\n",
                launchName);
        return;
    }
    int declaredWave = found.wave;
    const int virtualWave = declaredWave >= 2 ? declaredWave
                                              : caj_vk_pt_needs_wave(launchName, rung, blockX, blockY, blockZ);
    char virtualName[300];
    __atomic_store_n(&caj_vk_last_virtual, 0, __ATOMIC_RELEASE);
    if (virtualWave >= 2) {
        const char* force = getenv("CAJETA_XPU_VK_FORCE_SUBGROUP");
        uint32_t sg = 0;
        if (force && *force) sg = (uint32_t) strtoul(force, NULL, 10);
        else if (!caj_vk_wave_runnable((uint32_t) virtualWave)) sg = caj_vk_virtual_width((uint32_t) virtualWave);
        uint32_t c = sg && sg < (uint32_t) virtualWave ? (uint32_t) virtualWave / sg : 1u;
        struct cajeta_xpu_module* ve = NULL;
        if (sg >= 4 && sg != (uint32_t) virtualWave && blockX > 0 && blockX % virtualWave == 0) {
            snprintf(virtualName, sizeof(virtualName), "%s$v%u", launchName, sg);
            pthread_mutex_lock(&g_xpu_cuda_lock);
            ve = cajeta_xpu_find_module(virtualName, CAJ_XPU_VULKAN);
            pthread_mutex_unlock(&g_xpu_cuda_lock);
        }
        if (ve && ve->image && ve->len >= 4) {
            launchName = virtualName;
            spirv = ve->image;
            len = ve->len;
            blockX /= (int32_t) c;
            declaredWave = 0;
            __atomic_store_n(&caj_vk_last_virtual, (int32_t) sg, __ATOMIC_RELEASE);
        }
    }
    // The rung resolved at device open: "<name>$pt" (the portable tile) or "<name>$f2" (f32 pairs) for a device
    // lacking a capability the module declares, "<name>$d2" for one with the mixed-float dot.
    char rungName[300];
    const char* baseName = launchName;
    const void* baseSpirv = spirv;
    uint64_t baseLen = len;
    struct cajeta_xpu_module* d2mod = NULL;
    if (__atomic_load_n(&caj_vk_last_virtual, __ATOMIC_ACQUIRE) == 0 && rung != CAJ_VK_RUNG_NATIVE) {
        if (rung == CAJ_VK_RUNG_NEEDS32) {
            snprintf(rungName, sizeof(rungName), "%s$pt", launchName);
            pthread_mutex_lock(&g_xpu_cuda_lock);
            struct cajeta_xpu_module* pe = cajeta_xpu_find_module(rungName, CAJ_XPU_VULKAN);
            uint32_t floor = pe && pe->image ? caj_vk_pt_floor(pe->image, pe->len) : 0;
            pthread_mutex_unlock(&g_xpu_cuda_lock);
            cajeta_xpu_note_launch_refusal(launchName, CAJ_XPU_VULKAN);
            g_xpu_refusal_reason = 11;
            fprintf(stderr,
                    "cajeta.xpu: [xpu-launch-refused] %s needs the portable tile, which lays "
                    "the tile out over at least %u lanes, and this Vulkan device runs subgroups of %u "
                    "to %u lanes%s\n", launchName, floor ? floor : 32u, g_xpu_vk.minSubgroupSize,
                    g_xpu_vk.maxSubgroupSize, g_xpu_vk.sizeCtlFeature ? "" : " with no size control");
            return;
        }
        const char* lacked = NULL;
        if (rung == CAJ_VK_RUNG_NONE) {
            const uint32_t missingCap = __cajeta_xpu_vk_spv_missing_capability(
                (const uint32_t*) spirv, (size_t) (len / 4), g_xpu_vk.caps, &lacked);
            cajeta_xpu_note_launch_refusal(launchName, CAJ_XPU_VULKAN);
            g_xpu_refusal_reason = 12;
            g_xpu_refusal_detail[0] = (int64_t) missingCap;
            fprintf(stderr,
                    "cajeta.xpu: [xpu-launch-refused] %s declares SPIR-V capability %s (%u), which "
                    "this Vulkan device has not enabled, and no rung keeps its results\n",
                    launchName, lacked ? lacked : "?", (unsigned) missingCap);
            return;
        }
        char* vn = rungName;
        snprintf(vn, sizeof(rungName), "%s%s", launchName,
                 rung == CAJ_VK_RUNG_PT ? "$pt" : rung == CAJ_VK_RUNG_F2 ? "$f2" : "$d2");
        pthread_mutex_lock(&g_xpu_cuda_lock);
        struct cajeta_xpu_module* ve = baseName == kernelName && found.rung == rung
            ? found.rungMod : cajeta_xpu_find_module(vn, CAJ_XPU_VULKAN);
        const int refused = ve ? ve->vkRefused : 1;
        const void* vimg = ve ? ve->image : NULL;
        const uint64_t vlen = ve ? ve->len : 0;
        pthread_mutex_unlock(&g_xpu_cuda_lock);
        if (rung == CAJ_VK_RUNG_PT && vimg && vlen >= 4 && caj_vk_pt_stages_shared(vimg, vlen)) {
            const int64_t threads = (int64_t) (blockX > 0 ? blockX : 1) * (blockY > 0 ? blockY : 1)
                * (blockZ > 0 ? blockZ : 1);
            if (threads != 32 && caj_vk_pt_layout(caj_vk_pt_floor(vimg, vlen), NULL) < 32u) {
                cajeta_xpu_note_launch_refusal(launchName, CAJ_XPU_VULKAN);
                g_xpu_refusal_reason = 11;
                fprintf(stderr,
                        "cajeta.xpu: [xpu-launch-refused] %s stages a tile through Shared memory, which on the "
                        "portable tile below 32 lanes needs a block of one 32-thread wave; this launch has %lld "
                        "threads and this Vulkan device runs subgroups of %u to %u lanes\n", launchName,
                        (long long) threads, g_xpu_vk.minSubgroupSize, g_xpu_vk.maxSubgroupSize);
                return;
            }
        }
        if (vimg && vlen >= 4 && !(rung == CAJ_VK_RUNG_D2 && refused)) {
            const int waveRefused = declaredWave >= 2 && !caj_vk_wave_runnable((uint32_t) declaredWave);
            if (rung != CAJ_VK_RUNG_D2 && !waveRefused && cajeta_xpu_first_rung_note(launchName)) {
                __cajeta_xpu_vk_spv_missing_capability((const uint32_t*) spirv, (size_t) (len / 4), g_xpu_vk.caps,
                                                       &lacked);
                char how[96] = "f32 pairs (@Float64Pairs)";
                if (rung == CAJ_VK_RUNG_PT) {
                    uint32_t P = 0;
                    uint32_t L = caj_vk_pt_layout(caj_vk_pt_floor(vimg, vlen), &P);
                    if (L && P > L)
                        snprintf(how, sizeof(how), "the portable tile over %u lanes of %u-lane subgroups", L, P);
                    else if (L)
                        snprintf(how, sizeof(how), "the portable tile over %u lanes", L);
                    else
                        snprintf(how, sizeof(how), "the portable tile");
                }
                fprintf(stderr, "cajeta: note: [xpu-rung] %s runs on %s: this device has not enabled %s\n",
                        launchName, how, lacked ? lacked : "a capability it declares");
            }
            launchName = vn;
            spirv = vimg;
            len = vlen;
            if (rung == CAJ_VK_RUNG_D2) d2mod = ve;
        }
    }
    if (declaredWave >= 2 && !caj_vk_wave_runnable((uint32_t) declaredWave)) {
        cajeta_xpu_note_launch_refusal(launchName, CAJ_XPU_VULKAN);
        g_xpu_refusal_reason = 3;
        fprintf(stderr,
                "cajeta.xpu: [xpu-launch-refused] %s declares @Wave(width = %d), and this "
                "Vulkan device runs subgroups of %u to %u lanes%s\n",
                launchName, declaredWave, g_xpu_vk.minSubgroupSize, g_xpu_vk.maxSubgroupSize,
                g_xpu_vk.sizeCtlFeature ? "" : " with no size control");
        return;
    }
    // A view is bound as its buffer's descriptor offset, which the device
    // allows only at multiples of minStorageBufferOffsetAlignment. One
    // anywhere else is invalid usage a driver may round down, so the launch
    // is refused naming the argument (kernel-load-alignment spec 5.1, 5.2).
    {
        const uint64_t a = g_xpu_vk.minStorageOffsetAlign;
        for (int i = 0; a > 1 && i < n; ++i) {
            int64_t handles[1 + 16];
            int nh = 0;
            if (kp->kind[i] == CAJETA_KP_BUFFER && argv[i]) {
                handles[nh++] = *(int64_t*) argv[i];
            } else if (kp->kind[i] == CAJETA_KP_BUFFER_ARRAY && argv[i]) {
                const int64_t* arr = (const int64_t*) argv[i];
                for (int64_t k = 0; k < arr[0] && k < 16; ++k) handles[nh++] = arr[1 + k];
            }
            for (int h = 0; h < nh; ++h) {
                struct cajeta_vk_buf* r = cajeta_xpu_vk_rec(handles[h]);
                if (!r || r->view_offset % a == 0) continue;
                cajeta_xpu_note_launch_refusal(kernelName, CAJ_XPU_VULKAN);
                g_xpu_refusal_reason = 9;
                g_xpu_refusal_detail[0] = i;
                g_xpu_refusal_detail[1] = (int64_t) a;
                g_xpu_refusal_detail[2] = (int64_t) r->view_offset;
                fprintf(stderr, "cajeta.xpu: [xpu-launch-refused] %s: argument %d is a view "
                        "at byte offset %llu, and this Vulkan device binds storage buffers "
                        "only at multiples of %llu bytes\n", kernelName, i,
                        (unsigned long long) r->view_offset, (unsigned long long) a);
                return;
            }
        }
    }
    int64_t bindings[64];
    uint8_t bkinds[64];                     // per-binding resource kind
    int64_t transient[64];                  // transient scalar view slots to free
    int64_t samplers[64];                   // transient VkSamplers (as int64)
    int ntrans = 0, nsamp = 0;
    int built = 1;
    cajeta_xpu_vk_scalar_begin_launch();    // arena headroom for this launch
    for (int i = 0; i < n; ++i) {
        switch (kp->kind[i]) {
            case CAJETA_KP_BUFFER:
                bindings[i] = *(int64_t*) argv[i];    // existing storage buffer
                bkinds[i] = CAJ_VKB_BUFFER;
                break;
            case CAJETA_KP_BUFFER_ARRAY:
                // argv[i] is the marshalled [int64 count, int64 h0 …] array itself.
                bindings[i] = (int64_t) (intptr_t) argv[i];
                bkinds[i] = CAJ_VKB_BUFFER_ARRAY;
                break;
            case CAJETA_KP_TEXTURE:
                // argv slot holds the Texture2D deviceHandle = texture-table index.
                bindings[i] = *(int64_t*) argv[i];
                bkinds[i] = CAJ_VKB_TEXTURE;
                break;
            case CAJETA_KP_IMAGE:
                // argv slot holds the Image2D deviceHandle = texture-table index.
                bindings[i] = *(int64_t*) argv[i];
                bkinds[i] = CAJ_VKB_STORAGE_IMAGE;
                break;
            case CAJETA_KP_ACCEL: {
                // argv slot points at the AS POD { i64 deviceHandle, u32 primitiveCount,
                // i32 impl }: native BLAS binds an acceleration-structure descriptor,
                // software BVH the storage buffer "$sw" reads as bvh[i].
                int32_t asImpl = ((const int32_t*) argv[i])[3];
                bindings[i] = *(int64_t*) argv[i];
                bkinds[i] = (asImpl == CAJ_AS_IMPL_SOFTWARE_BVH) ? CAJ_VKB_BUFFER
                                                                 : CAJ_VKB_ACCEL;
                break;
            }
            case CAJETA_KP_SAMPLER: {
                // argv slot points at the by-value Sampler POD { i32 filter, i32 address }.
                const int32_t* modes = (const int32_t*) argv[i];
                int64_t s = cajeta_xpu_vk_make_sampler(modes[0], modes[1]);
                if (!s) { built = 0; break; }
                bindings[i] = s;
                bkinds[i] = CAJ_VKB_SAMPLER;
                samplers[nsamp++] = s;
                break;
            }
            default: {   // scalar by value -> a slot in the persistent arena
                uint32_t sz = kp->byteSize[i] ? kp->byteSize[i] : 4u;
                int64_t h = cajeta_xpu_vk_scalar_push(argv[i], sz);
                if (!h) { built = 0; break; }
                bindings[i] = h;
                bkinds[i] = CAJ_VKB_BUFFER;
                transient[ntrans++] = h;
                break;
            }
        }
        if (!built) break;
    }
    if (!built) {
        cajeta_xpu_note_launch_refusal(launchName, CAJ_XPU_VULKAN);
        fprintf(stderr, "cajeta.xpu: could not stage a scalar or sampler argument of "
                "Vulkan kernel '%s'\n", launchName);
    }
    // A checked `align:` build's fault record: zero it, bind it after the
    // kernel's own bindings, flush after the launch and read it back.
    int alignChecked = 0;
    int nb = n;
    if (built && n < 64 && caj_vk_has_fault_binding(spirv, len, (uint32_t) n)) {
        if (!g_vk_align_fault) g_vk_align_fault = caj_vk_alloc_pref(16, 1);
        void* rec = g_vk_align_fault ? cajeta_xpu_vk_mapped(g_vk_align_fault) : NULL;
        if (rec) {
            cajeta_xpu_vk_note_host_access(g_vk_align_fault, 1);
            memset(rec, 0, 16);
            bindings[n] = g_vk_align_fault;
            bkinds[n] = CAJ_VKB_BUFFER;
            nb = n + 1;
            alignChecked = 1;
        }
    }
    if (built && d2mod
            && !cajeta_xpu_vk_pipe_builds(spirv, len, launchName, bkinds, nb,
                                          (unsigned) (blockX > 0 ? blockX : 1),
                                          (unsigned) (blockY > 0 ? blockY : 1),
                                          (unsigned) (blockZ > 0 ? blockZ : 1),
                                          (unsigned) (sharedBytes > 0 ? sharedBytes : 0),
                                          (int) specCount, specValues)) {
        d2mod->vkRefused = 1;
        fprintf(stderr, "cajeta: note: [xpu-rung] %s runs its base kernel: the mixed-float dot "
                "variant's pipeline would not build\n", baseName);
        launchName = baseName;
        spirv = baseSpirv;
        len = baseLen;
    }
    if (built) {
        const int64_t failedBefore = __cajeta_xpu_launch_failures();
        cajeta_xpu_vk_launch(spirv, len, launchName, bindings, bkinds, nb,
                             (unsigned) gridX, (unsigned) gridY, (unsigned) gridZ,
                             (unsigned) (blockX > 0 ? blockX : 1),
                             (unsigned) (blockY > 0 ? blockY : 1),
                             (unsigned) (blockZ > 0 ? blockZ : 1),
                             (unsigned) (sharedBytes > 0 ? sharedBytes : 0),
                             (int) specCount, specValues);
        size_t kl = strlen(kernelName);
        if (launchName != kernelName && strncmp(launchName, kernelName, kl) == 0 && launchName[kl] == '$'
                && __cajeta_xpu_launch_failures() == failedBefore)
            cajeta_xpu_rung_note(kernelName, launchName + kl);
    }
    if (built && alignChecked) {
        uint32_t rec[4] = {0, 0, 0, 0};
        cajeta_xpu_vk_flush();
        cajeta_xpu_vk_read(g_vk_align_fault, rec, sizeof rec);
        cajeta_xpu_note_align_fault(kernelName, CAJ_XPU_VULKAN, (int64_t) rec[0],
                                    (int64_t) (((uint64_t) rec[3] << 32) | rec[2]));
    }
    for (int i = 0; i < ntrans; ++i) cajeta_xpu_vk_free(transient[i]);
    for (int i = 0; i < nsamp; ++i) cajeta_xpu_vk_destroy_sampler(samplers[i]);
    cajeta_xpu_vk_scalar_end_launch();
}

// Dispatch a launch to whatever backend is active, on its current device.
void cajeta_xpu_census_note_launch(const char* name);

static void caj_xpu_dispatch_raw_backend(const char* kernelName,
                             int32_t gridX, int32_t gridY, int32_t gridZ,
                             int32_t blockX, int32_t blockY, int32_t blockZ,
                             uint32_t sharedBytes, void* argv,
                             int64_t streamHandle,
                             int32_t specCount, const int32_t* specValues);

// The census counts here, the one seam every launch passes through: a launch
// the failure counter did not mark is a launch that ran.
static void caj_xpu_dispatch_raw(const char* kernelName,
                             int32_t gridX, int32_t gridY, int32_t gridZ,
                             int32_t blockX, int32_t blockY, int32_t blockZ,
                             uint32_t sharedBytes, void* argv,
                             int64_t streamHandle,
                             int32_t specCount, const int32_t* specValues) {
    const int64_t failuresBefore = __cajeta_xpu_launch_failures();
    const int64_t mineBefore = g_xpu_launch_failures_mine;
    caj_xpu_dispatch_raw_backend(kernelName, gridX, gridY, gridZ, blockX, blockY,
                                 blockZ, sharedBytes, argv, streamHandle,
                                 specCount, specValues);
    if (__cajeta_xpu_launch_failures() == failuresBefore)
        cajeta_xpu_census_note_launch(kernelName);
    cajeta_xpu_raise_counted_failure(kernelName, cajeta_xpu_active_backend(), mineBefore);
}

// Holds a launch to its kernel's stated extents (kernel-buffer-extents 3): when a buffer cannot hold what
// its parameter states, the launch is refused with reason 14 and nothing runs.
static int caj_xpu_extent_refused(const char* name, void* argv, int32_t gridX, int32_t gridY, int32_t gridZ) {
    if (!__atomic_load_n(&g_xpu_extent_kernels, __ATOMIC_RELAXED)) return 0;
    // The kernel's record, kept by the launch site's name and the registry's generation.
    static __thread struct { const char* key; unsigned gen; struct cajeta_kparams* kp; } sites[256];
    uintptr_t h = (uintptr_t) name;
    h ^= h >> 17; h *= (uintptr_t) 0x9E3779B97F4A7C15ull; h ^= h >> 29;
    const unsigned at = (unsigned) h & 255u;
    const unsigned gen = g_xpu_registry_gen;
    if (sites[at].key != name || sites[at].gen != gen) {
        sites[at].kp = cajeta_xpu_find_kparams(name);
        sites[at].key = name;
        sites[at].gen = gen;
    }
    struct cajeta_kparams* kp = sites[at].kp;
    // The stated grid first (kernel-buffer-extents 8): reason 16, the dimension, what was stated and the grid.
    if (kp && kp->grid && argv) {
        const int64_t grid[3] = {(int64_t) (uint32_t) gridX, (int64_t) (uint32_t) gridY, (int64_t) (uint32_t) gridZ};
        int64_t told[3] = {0, 0, 0};
        const int32_t dim = kp->grid((void**) argv, grid, told);
        if (dim >= 0) {
            if (g_cpu_lengths_argv == argv) g_cpu_lengths_argv = NULL;
            cajeta_xpu_note_launch_refusal(name, cajeta_xpu_active_backend());
            g_xpu_refusal_reason = 16;
            g_xpu_refusal_detail[0] = dim;
            g_xpu_refusal_detail[1] = told[0];
            g_xpu_refusal_detail[2] = told[1];
            const char* text = (const char*) (intptr_t) told[2];
            g_xpu_refusal_text[0][0] = 0;
            snprintf(g_xpu_refusal_text[1], sizeof g_xpu_refusal_text[1], "%s", text ? text : "");
            return 1;
        }
    }
    if (!kp || !kp->extents || !argv || g_cpu_lengths_argv != argv || !g_cpu_lengths_mine) return 0;
    int64_t out[4] = {0, 0, 0, 0};
    const int32_t which = kp->extents((void**) argv, g_cpu_lengths_mine, out);
    if (which < 0) return 0;
    g_cpu_lengths_argv = NULL;
    cajeta_xpu_note_launch_refusal(name, cajeta_xpu_active_backend());
    g_xpu_refusal_reason = 14;
    g_xpu_refusal_detail[0] = which;
    g_xpu_refusal_detail[1] = out[0];
    g_xpu_refusal_detail[2] = out[1];
    for (int t = 0; t < 2; ++t) {
        const char* text = (const char*) (intptr_t) out[2 + t];
        snprintf(g_xpu_refusal_text[t], sizeof g_xpu_refusal_text[t], "%s", text ? text : "");
    }
    return 1;
}

static void caj_xpu_dispatch_raw_backend(const char* kernelName,
                             int32_t gridX, int32_t gridY, int32_t gridZ,
                             int32_t blockX, int32_t blockY, int32_t blockZ,
                             uint32_t sharedBytes, void* argv,
                             int64_t streamHandle,
                             int32_t specCount, const int32_t* specValues) {
    if (caj_xpu_extent_refused(kernelName, argv, gridX, gridY, gridZ)) return;
    int backend = cajeta_xpu_active_backend();
    switch (backend) {
        case CAJ_XPU_CUDA:
            cajeta_xpu_launch_cuda(kernelName, gridX, gridY, gridZ,
                                   blockX, blockY, blockZ, sharedBytes, argv,
                                   streamHandle, specCount, specValues);
            return;
        case CAJ_XPU_HIP:
            cajeta_xpu_launch_hip(kernelName, gridX, gridY, gridZ,
                                  blockX, blockY, blockZ, sharedBytes, argv,
                                  streamHandle, specCount, specValues);
            return;
        case CAJ_XPU_VULKAN:
            // Vulkan submits on its own queue: the stream handle is accepted, not used.
            (void) streamHandle;
            cajeta_xpu_launch_vulkan(kernelName, gridX, gridY, gridZ,
                                     blockX, blockY, blockZ,
                                     (int32_t) sharedBytes, argv,
                                     specCount, specValues);
            return;
        case CAJ_XPU_CPU:
            // CPU launches run synchronously; the stream is ordering-irrelevant.
            (void) streamHandle;
            cajeta_xpu_launch_cpu(kernelName, gridX, gridY, gridZ,
                                  blockX, blockY, blockZ,
                                  (int32_t) sharedBytes, argv,
                                  specCount, specValues);
            return;
        default: return;   // none: diagnostic emitted
    }
}

// The profiler's dispatch-record seam lives HERE, the single point every launch
// passes through; a hook one level up would be two call sites, not one.
typedef struct {
    const char* kernelName;
    int32_t gridX, gridY, gridZ, blockX, blockY, blockZ;
    uint32_t sharedBytes;
    void* argv;
    int64_t streamHandle;
    int32_t specCount;
    const int32_t* specValues;
} CajXpuDispatchArgs;

// Trampoline that replays a recorded dispatch from the profiler's launch hook.
static void caj_xpu_dispatch_thunk(void* p) {
    CajXpuDispatchArgs* a = (CajXpuDispatchArgs*) p;
    caj_xpu_dispatch_raw(a->kernelName, a->gridX, a->gridY, a->gridZ,
                         a->blockX, a->blockY, a->blockZ, a->sharedBytes,
                         a->argv, a->streamHandle, a->specCount, a->specValues);
}

static void* caj_record_begin(const char* kernelName,
                              int32_t gx, int32_t gy, int32_t gz,
                              int32_t bx, int32_t by, int32_t bz,
                              uint32_t sharedBytes, void* argv, int64_t stream);
static void caj_record_end(void* rec);

static void caj_xpu_dispatch_seam(const char* kernelName,
                                  int32_t gridX, int32_t gridY, int32_t gridZ,
                                  int32_t blockX, int32_t blockY, int32_t blockZ,
                                  uint32_t sharedBytes, void* argv,
                                  int64_t streamHandle,
                                  int32_t specCount, const int32_t* specValues,
                                  int32_t deviceId);

// Dispatch, recorded when CAJETA_XPU_RECORD asks (cajeta_xpu_record.c).
static void caj_xpu_dispatch(const char* kernelName,
                             int32_t gridX, int32_t gridY, int32_t gridZ,
                             int32_t blockX, int32_t blockY, int32_t blockZ,
                             uint32_t sharedBytes, void* argv,
                             int64_t streamHandle,
                             int32_t specCount, const int32_t* specValues,
                             int32_t deviceId) {
    void* rec = caj_record_begin(kernelName, gridX, gridY, gridZ, blockX, blockY,
                                 blockZ, sharedBytes, argv, streamHandle);
    caj_xpu_dispatch_seam(kernelName, gridX, gridY, gridZ, blockX, blockY, blockZ,
                          sharedBytes, argv, streamHandle, specCount, specValues,
                          deviceId);
    if (rec) caj_record_end(rec);
}

// Dispatch through the profiler seam: unarmed, the raw dispatch; armed, the thunk.
static void caj_xpu_dispatch_seam(const char* kernelName,
                                  int32_t gridX, int32_t gridY, int32_t gridZ,
                                  int32_t blockX, int32_t blockY, int32_t blockZ,
                                  uint32_t sharedBytes, void* argv,
                                  int64_t streamHandle,
                                  int32_t specCount, const int32_t* specValues,
                                  int32_t deviceId) {
    if (__cajeta_prof_gpu_sink_count() == 0) {
        caj_xpu_dispatch_raw(kernelName, gridX, gridY, gridZ, blockX, blockY,
                             blockZ, sharedBytes, argv, streamHandle,
                             specCount, specValues);
        return;
    }
    CajXpuDispatchArgs a = { kernelName, gridX, gridY, gridZ, blockX, blockY,
                             blockZ, sharedBytes, argv, streamHandle,
                             specCount, specValues };
    __cajeta_prof_gpu_launch(kernelName, gridX, gridY, gridZ,
                             blockX, blockY, blockZ, sharedBytes, streamHandle,
                             deviceId, cajeta_xpu_active_backend(),
                             caj_xpu_dispatch_thunk, &a);
}

// How many devices the backend exposes (>= 1) — the space `deviceId` indexes. Best-effort.
static int caj_xpu_device_count(int backend) {
    switch (backend) {
        case CAJ_XPU_HIP: {
            int c = 0;
            if (g_xpu_hip.hipGetDeviceCount &&
                g_xpu_hip.hipGetDeviceCount(&c) == 0 && c > 0) return c;
            return 1;
        }
        case CAJ_XPU_CUDA: {
            int c = 0;
            if (g_xpu_cuda.cuDeviceGetCount &&
                g_xpu_cuda.cuDeviceGetCount(&c) == 0 && c > 0) return c;
            return 1;
        }
        case CAJ_XPU_VULKAN: {
#if defined(CAJETA_RT_HAS_VULKAN)
            uint32_t c = 0;
            if (g_xpu_vk.vkEnumeratePhysicalDevices && g_xpu_vk.instance &&
                g_xpu_vk.vkEnumeratePhysicalDevices(g_xpu_vk.instance, &c, NULL)
                    == VK_SUCCESS && c > 0) return (int) c;
#endif
            return 1;
        }
        case CAJ_XPU_CPU:
        default:
            return 1;
    }
}

// The versioned host-source launch entry point (ABI v3). `deviceId`: -1 = the active
// device, >= 0 = an index into the backend's devices, honored above 0 on HIP only;
// out of range or unsupported is a diagnosed no-op. Frozen: add a v4, never a field.
static int caj_xpu_block_refused(const char* name, int32_t bx, int32_t by, int32_t bz);
static int caj_xpu_shared_refused(const char* name, uint32_t dynBytes);
static uint64_t caj_xpu_manifest_lds(const char* name, int backend);
static int64_t caj_xpu_lds_limit(void);

void __cajeta_xpu_launch_v3(const char* kernelName,
                            int32_t gridX, int32_t gridY, int32_t gridZ,
                            int32_t blockX, int32_t blockY, int32_t blockZ,
                            uint32_t sharedBytes, void* argv,
                            int64_t streamHandle, int32_t deviceId,
                            int32_t specCount, const int32_t* specValues) {
    if (!kernelName) return;
    if (specCount < 0 || !specValues) specCount = 0;
    // Every launch starts with a clean refusal record, so Device.checkLaunch()
    // after this call reports only THIS launch, never a prior thread-local one.
    cajeta_xpu_clear_launch_refusal();
    if (caj_xpu_block_refused(kernelName, blockX, blockY, blockZ)) return;
    if (caj_xpu_shared_refused(kernelName, sharedBytes)) return;

    if (deviceId >= 0) {
        int backend = cajeta_xpu_active_backend();
        int count = caj_xpu_device_count(backend);
        if (deviceId >= count) {
            fprintf(stderr,
                    "cajeta.xpu: launch deviceId %d out of range (%s exposes "
                    "%d device%s); launch skipped\n",
                    deviceId, cajeta_xpu_backend_name(backend), count,
                    count == 1 ? "" : "s");
            return;   // defined no-op, no UB
        }
        if (deviceId > 0) {
            if (backend == CAJ_XPU_HIP && g_xpu_hip.hipSetDevice) {
                // Restored below so later launches and buffer ops keep the default.
                int prev = g_xpu_hip.device;
                g_xpu_hip.hipSetDevice(deviceId);
                caj_xpu_dispatch(kernelName, gridX, gridY, gridZ,
                                 blockX, blockY, blockZ, sharedBytes, argv,
                                 streamHandle, specCount, specValues, deviceId);
                g_xpu_hip.hipSetDevice(prev);
                return;
            }
            fprintf(stderr,
                    "cajeta.xpu: per-launch targeting to deviceId %d not yet "
                    "implemented for backend %s (only deviceId 0/-1); launch "
                    "skipped\n",
                    deviceId, cajeta_xpu_backend_name(backend));
            return;
        }
        // deviceId == 0 falls through: the default device on every backend.
    }

    caj_xpu_dispatch(kernelName, gridX, gridY, gridZ,
                     blockX, blockY, blockZ, sharedBytes, argv, streamHandle,
                     specCount, specValues, deviceId);
}

// Compat shim (ABI v2): no spec override. Frozen signature.
void __cajeta_xpu_launch_v2(const char* kernelName,
                            int32_t gridX, int32_t gridY, int32_t gridZ,
                            int32_t blockX, int32_t blockY, int32_t blockZ,
                            uint32_t sharedBytes, void* argv,
                            int64_t streamHandle, int32_t deviceId) {
    __cajeta_xpu_launch_v3(kernelName, gridX, gridY, gridZ,
                           blockX, blockY, blockZ, sharedBytes, argv,
                           streamHandle, deviceId, /*specCount=*/0, /*specValues=*/NULL);
}

// Backward-compat shim (the original entry point): v2 with deviceId = -1. Frozen.
void __cajeta_xpu_launch(const char* kernelName,
                         int32_t gridX, int32_t gridY, int32_t gridZ,
                         int32_t blockX, int32_t blockY, int32_t blockZ,
                         uint32_t sharedBytes, void* argv, int64_t streamHandle) {
    __cajeta_xpu_launch_v2(kernelName, gridX, gridY, gridZ,
                           blockX, blockY, blockZ, sharedBytes, argv,
                           streamHandle, /*deviceId=*/-1);
}

// Register a kernel's compiled device image under its entry name + backend id; the
// launch path resolves by (name, active backend) and loads lazily on first use.
static void cajeta_xpu_register_module_impl(const char* kernelName,
                                            const void* image, uint64_t len,
                                            int backend) {
    if (!kernelName || !image) return;
    pthread_mutex_lock(&g_xpu_cuda_lock);
    // Re-registration OVERWRITES: the old image died with the JIT that embedded it.
    int i;
    struct cajeta_xpu_module* e = NULL;
    for (i = 0; i < g_xpu_module_count; i++) {
        if (CAJ_MODULE(i)->backend == backend &&
            strncmp(CAJ_MODULE(i)->name, kernelName,
                    sizeof(CAJ_MODULE(i)->name)) == 0) {
            e = CAJ_MODULE(i);
            break;
        }
    }
    if (!e && (e = (struct cajeta_xpu_module*) caj_reg_make(&g_xpu_modules, g_xpu_module_count))) {
        g_xpu_module_count++;
        strncpy(e->name, kernelName, sizeof(e->name) - 1);
        e->name[sizeof(e->name) - 1] = '\0';
        e->backend = backend;
    }
    if (!e) {
        fprintf(stderr,
                "cajeta.xpu: the kernel registry cannot grow past %d entries; dropping '%s'\n",
                g_xpu_module_count, kernelName);
    }
    if (e) {
        e->image = image;
        e->len = len;
        e->module = NULL;
        e->function = NULL;
        e->specState = 0;
        e->lastSpecCount = -1;
        e->placeState = 0;
        e->vkRefused = 0;
        e->vkRung = 0;
        const char* cut = strrchr(kernelName, '$');
        if (cut) {
            char base[256];
            snprintf(base, sizeof(base), "%.*s", (int) (cut - kernelName), kernelName);
            struct cajeta_xpu_module* b = cajeta_xpu_find_module(base, backend);
            if (b) b->vkRung = 0;
        }
    }
    g_xpu_registry_gen++;
    pthread_mutex_unlock(&g_xpu_cuda_lock);
}

// Backend-tagged registration — what the per-backend ctors emit.
void __cajeta_xpu_register_module_be(const char* kernelName, const void* image,
                                     uint64_t len, int32_t backend) {
    cajeta_xpu_register_module_impl(kernelName, image, len, (int) backend);
}

// Legacy entry point: registers as backend -1, which lookup treats as serves-any. Frozen.
void __cajeta_xpu_register_module(const char* kernelName, const void* image,
                                  uint64_t len) {
    cajeta_xpu_register_module_impl(kernelName, image, len, -1);
}

// --- kernel manifests (xpu-tile-manifest §12.1) ------------------------------
// One per (name, backend, arch): the manifest JSON embedded beside that device code.
struct cajeta_xpu_manifest {
    char name[256];
    int backend;
    char arch[64];
    const char* json;
    uint64_t len;
    uint64_t lds;   // footprint.ldsStaticBytes, read at registration; 0 when absent
    uint64_t laneLds[3];   // footprint.ldsLaneMapBytes: the staging a probed lane map drops
};
static struct caj_reg g_xpu_manifests = { {0}, sizeof(struct cajeta_xpu_manifest) };
#define CAJ_MANIFEST(i) ((struct cajeta_xpu_manifest*) caj_reg_at(&g_xpu_manifests, (i)))
static int g_xpu_manifest_count;
static uint32_t g_xpu_manifest_gen;   // bumped on every registration

void* __cajeta_new_array_header(uint64_t header_size, uint64_t elem_size,
                                uint64_t count);

// The unsigned number after `"ldsStaticBytes":` in `json`, or 0 when it is absent.
static uint64_t caj_xpu_json_lds(const char* json, uint64_t len) {
    static const char key[] = "\"ldsStaticBytes\":";
    const size_t kl = sizeof(key) - 1;
    for (uint64_t j = 0; j + kl < len; j++) {
        if (memcmp(json + j, key, kl) != 0) continue;
        uint64_t v = 0, k = j + kl;
        while (k < len && (json[k] == ' ' || json[k] == '\n' || json[k] == '\r' || json[k] == '\t')) k++;
        for (; k < len && json[k] >= '0' && json[k] <= '9'; k++)
            v = v * 10 + (uint64_t) (json[k] - '0');
        return v;
    }
    return 0;
}

/** footprint.ldsLaneMapBytes's three counts into `out`, zeros when the manifest records none. */
static void caj_xpu_json_lane_lds(const char* json, uint64_t len, uint64_t out[3]) {
    static const char key[] = "\"ldsLaneMapBytes\":";
    const size_t kl = sizeof(key) - 1;
    out[0] = out[1] = out[2] = 0;
    for (uint64_t j = 0; j + kl < len; j++) {
        if (memcmp(json + j, key, kl) != 0) continue;
        uint64_t k = j + kl;
        while (k < len && json[k] != '[') k++;
        for (int i = 0; i < 3 && k < len; i++) {
            while (k < len && (json[k] < '0' || json[k] > '9')) { if (json[k] == ']') return; k++; }
            uint64_t v = 0;
            for (; k < len && json[k] >= '0' && json[k] <= '9'; k++) v = v * 10 + (uint64_t) (json[k] - '0');
            out[i] = v;
        }
        return;
    }
}

// Record one kernel's manifest JSON under (name, backend, arch), overwriting a repeat.
void __cajeta_xpu_register_kernel_manifest(const char* kernelName,
                                           int32_t backend, const char* arch,
                                           const void* json, uint64_t len) {
    if (!kernelName || !json) return;
    if (!arch) arch = "";
    pthread_mutex_lock(&g_xpu_cuda_lock);
    struct cajeta_xpu_manifest* e = NULL;
    int i;
    for (i = 0; i < g_xpu_manifest_count; i++) {
        if (CAJ_MANIFEST(i)->backend == (int) backend &&
            strncmp(CAJ_MANIFEST(i)->name, kernelName,
                    sizeof(CAJ_MANIFEST(i)->name)) == 0 &&
            strncmp(CAJ_MANIFEST(i)->arch, arch,
                    sizeof(CAJ_MANIFEST(i)->arch)) == 0) {
            e = CAJ_MANIFEST(i);
            break;
        }
    }
    if (!e && (e = (struct cajeta_xpu_manifest*) caj_reg_make(&g_xpu_manifests, g_xpu_manifest_count))) {
        g_xpu_manifest_count++;
        strncpy(e->name, kernelName, sizeof(e->name) - 1);
        e->name[sizeof(e->name) - 1] = '\0';
        strncpy(e->arch, arch, sizeof(e->arch) - 1);
        e->arch[sizeof(e->arch) - 1] = '\0';
        e->backend = (int) backend;
    }
    if (!e) {
        fprintf(stderr,
                "cajeta.xpu: the kernel manifest registry cannot grow past %d entries; dropping '%s'\n",
                g_xpu_manifest_count, kernelName);
    } else {
        e->json = (const char*) json;
        e->len = len;
        e->lds = caj_xpu_json_lds(e->json, len);
        caj_xpu_json_lane_lds(e->json, len, e->laneLds);
    }
    __atomic_add_fetch(&g_xpu_manifest_gen, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_xpu_cuda_lock);
}


// --- the pinned launch block (workgroup-reduce 6.8) --------------------------
// The `"block": [x, y, z]` a manifest records, or 0 when it records none.
static int caj_xpu_manifest_block(const char* json, uint64_t len, int32_t out[3]) {
    static const char key[] = "\"block\":";
    const size_t kl = sizeof(key) - 1;
    for (uint64_t j = 0; j + kl < len; j++) {
        if (memcmp(json + j, key, kl) != 0) continue;
        const char* p = json + j + kl;
        const char* end = json + len;
        while (p < end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++;
        if (p >= end || *p != '[') return 0;
        p++;
        for (int d = 0; d < 3; d++) {
            while (p < end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t' || *p == ',')) p++;
            if (p >= end || *p < '0' || *p > '9') return 0;
            int32_t v = 0;
            while (p < end && *p >= '0' && *p <= '9') {
                v = v * 10 + (*p - '0');
                if (v > (1 << 20)) return 0;
                p++;
            }
            out[d] = v;
        }
        return out[0] > 0 && out[1] > 0 && out[2] > 0;
    }
    return 0;
}

#define CAJ_XPU_PIN_SLOTS 1024
struct caj_xpu_pin {
    const char* name;   // the launch site's name constant
    int backend;
    uint32_t gen;       // g_xpu_manifest_gen when filled
    int has;
    int32_t b[3];
};
static struct caj_xpu_pin g_xpu_pins[CAJ_XPU_PIN_SLOTS];

// The block `name` was built for on `backend`, cached by name pointer; 0 when unpinned.
static int caj_xpu_pinned_block(const char* name, int backend, int32_t out[3]) {
    int has = 0;
    pthread_mutex_lock(&g_xpu_cuda_lock);
    size_t h = (size_t) (((uintptr_t) name >> 4) ^ (uintptr_t) backend) % CAJ_XPU_PIN_SLOTS;
    struct caj_xpu_pin* slot = NULL;
    for (int probe = 0; probe < 8; probe++) {
        struct caj_xpu_pin* e = &g_xpu_pins[(h + probe) % CAJ_XPU_PIN_SLOTS];
        if ((e->name == name && e->backend == backend) || !e->name) { slot = e; break; }
    }
    if (slot && slot->name == name && slot->backend == backend && slot->gen == g_xpu_manifest_gen) {
        has = slot->has;
        memcpy(out, slot->b, sizeof slot->b);
    } else {
        int32_t b[3] = {0, 0, 0};
        for (int i = 0; i < g_xpu_manifest_count; i++) {
            struct cajeta_xpu_manifest* m = CAJ_MANIFEST(i);
            if (m->backend != backend || !m->json ||
                strncmp(m->name, name, sizeof(m->name)) != 0)
                continue;
            has = caj_xpu_manifest_block(m->json, m->len, b);
            break;
        }
        memcpy(out, b, sizeof b);
        if (slot) {
            slot->name = name;
            slot->backend = backend;
            slot->gen = g_xpu_manifest_gen;
            slot->has = has;
            memcpy(slot->b, b, sizeof b);
        }
    }
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    return has;
}

#define CAJ_XPU_LDS_SLOTS 1024
struct caj_xpu_lds_slot {
    uint64_t hash;      // FNV-1a of (backend, base name)
    uint32_t gen;       // g_xpu_manifest_gen when filled
    int filled;
    uint64_t lds;
    uint64_t laneLds[3];
};
static struct caj_xpu_lds_slot g_xpu_lds_slots[CAJ_XPU_LDS_SLOTS];

// The figure a launch site's name read last, verified by its bytes: a hit hashes no name.
struct caj_xpu_lds_site {
    const char* key;
    char name[232];
    int32_t backend;
    uint32_t gen;                    // g_xpu_manifest_gen when filled
    uint64_t lds;
    uint64_t laneLds[3];
};
#define CAJ_XPU_LDS_SITES 1024   // a power of two
static struct caj_xpu_lds_site g_xpu_lds_sites[CAJ_XPU_LDS_SITES];

// The site record `name` hashes to by its address.
static struct caj_xpu_lds_site* caj_xpu_lds_site_of(const char* name) {
    uintptr_t h = (uintptr_t) name;
    h ^= h >> 17; h *= (uintptr_t) 0x9E3779B97F4A7C15ull; h ^= h >> 29;
    return &g_xpu_lds_sites[(unsigned) h & (CAJ_XPU_LDS_SITES - 1)];
}

// `lds` less the lane arrays `laneMap` says a device keeps out of shared memory.
static uint64_t caj_xpu_lds_less_lanes(uint64_t lds, const uint64_t lane[3], uint32_t laneMap) {
    for (int i = 0; i < 3; i++)
        if ((laneMap & (1u << i)) && lane[i] <= lds) lds -= lane[i];
    return lds;
}

// The static shared-memory bytes `name`'s manifest records on `backend`, or 0; a virtual
// variant ("k$v64") reads its kernel's record. Kept by site, then by name, until the next registration.
static uint64_t caj_xpu_manifest_lds(const char* name, int backend) {
    const uint32_t laneMap = backend == CAJ_XPU_VULKAN ? (uint32_t) __cajeta_xpu_vk_lane_map() : 0u;
    uint64_t lane[3] = {0, 0, 0};
    struct caj_xpu_lds_site* site = caj_xpu_lds_site_of(name);
    pthread_mutex_lock(&g_xpu_cuda_lock);
    if (site->key == name && site->backend == backend && site->gen == g_xpu_manifest_gen
            && strcmp(site->name, name) == 0) {
        const uint64_t kept = site->lds;
        memcpy(lane, site->laneLds, sizeof(lane));
        pthread_mutex_unlock(&g_xpu_cuda_lock);
        return caj_xpu_lds_less_lanes(kept, lane, laneMap);
    }
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    size_t n = strcspn(name, "$");
    if (n >= sizeof(CAJ_MANIFEST(0)->name)) return 0;
    uint64_t h = 1469598103934665603ULL ^ (uint64_t) (uint32_t) backend;
    for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char) name[i]) * 1099511628211ULL;
    struct caj_xpu_lds_slot* slot = &g_xpu_lds_slots[h % CAJ_XPU_LDS_SLOTS];
    uint64_t v = 0;
    pthread_mutex_lock(&g_xpu_cuda_lock);
    if (slot->filled && slot->hash == h && slot->gen == g_xpu_manifest_gen) {
        v = slot->lds;
        memcpy(lane, slot->laneLds, sizeof(lane));
    } else {
        for (int i = 0; i < g_xpu_manifest_count; i++) {
            const struct cajeta_xpu_manifest* e = CAJ_MANIFEST(i);
            if (e->backend != backend || !e->json || strncmp(e->name, name, n) != 0 || e->name[n])
                continue;
            v = e->lds;
            memcpy(lane, e->laneLds, sizeof(lane));
            break;
        }
        slot->hash = h;
        slot->gen = g_xpu_manifest_gen;
        slot->filled = 1;
        slot->lds = v;
        memcpy(slot->laneLds, lane, sizeof(lane));
    }
    const size_t full = strlen(name);
    if (full < sizeof(site->name)) {
        site->key = name;
        memcpy(site->name, name, full + 1);
        site->backend = backend;
        site->gen = g_xpu_manifest_gen;
        site->lds = v;
        memcpy(site->laneLds, lane, sizeof(lane));
    }
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    return caj_xpu_lds_less_lanes(v, lane, laneMap);
}

// The static shared-memory bytes `kernelName`'s manifest records on `backend`, or 0.
uint64_t __cajeta_xpu_kernel_manifest_lds(const char* kernelName, int32_t backend) {
    return kernelName ? caj_xpu_manifest_lds(kernelName, (int) backend) : 0;
}

// The most shared memory one block may use on the active device (the opt-in ceiling where
// that is larger), or 0 when the device does not say.
static int64_t caj_xpu_lds_limit(void) {
    int64_t a = __cajeta_xpu_device_geometry(CAJETA_XPU_GEO_LDS_BYTES_PER_BLOCK);
    int64_t b = __cajeta_xpu_device_geometry(CAJETA_XPU_GEO_LDS_BYTES_PER_BLOCK_OPTIN);
    return b > a ? b : a;
}

// Refuses, with reason 7, a GPU launch whose static and dynamic shared memory exceed the
// device's limit, before the driver sees it.
static int caj_xpu_shared_refused(const char* name, uint32_t dynBytes) {
    int backend = cajeta_xpu_active_backend();
    if (backend != CAJ_XPU_CUDA && backend != CAJ_XPU_HIP && backend != CAJ_XPU_VULKAN) return 0;
    const int64_t limit = caj_xpu_lds_limit();
    const uint64_t stat = caj_xpu_manifest_lds(name, backend);
    if (limit <= 0 || stat + dynBytes <= (uint64_t) limit) return 0;
    cajeta_xpu_note_launch_refusal(name, backend);
    g_xpu_refusal_reason = 7;
    fprintf(stderr,
            "cajeta.xpu: [xpu-launch-refused] %s needs %llu bytes of shared memory a block "
            "(%llu static, %u dynamic) and this device allows %lld\n",
            name, (unsigned long long) (stat + dynBytes), (unsigned long long) stat, dynBytes,
            (long long) limit);
    return 1;
}

// Refuses, with reason 6, a GPU launch whose block exceeds the device's limit, and with
// reason 4 one whose block is not the one its kernel was built for.
static int caj_xpu_block_refused(const char* name, int32_t bx, int32_t by, int32_t bz) {
    int backend = cajeta_xpu_active_backend();
    if (backend == CAJ_XPU_CUDA || backend == CAJ_XPU_HIP || backend == CAJ_XPU_VULKAN) {
        const int64_t maxThreads =
            __cajeta_xpu_device_geometry(CAJETA_XPU_GEO_MAX_THREADS_PER_BLOCK);
        const int64_t maxX = __cajeta_xpu_device_geometry(CAJETA_XPU_GEO_MAX_BLOCK_DIM_X);
        const int64_t threads = (int64_t) bx * by * bz;
        if ((maxThreads > 0 && threads > maxThreads) || (maxX > 0 && bx > maxX)) {
            cajeta_xpu_note_launch_refusal(name, backend);
            g_xpu_refusal_reason = 6;
            fprintf(stderr,
                    "cajeta.xpu: [xpu-launch-refused] %s launches block [%d, %d, %d], "
                    "%lld work-items, and this device allows %lld a block and %lld in x\n",
                    name, bx, by, bz, (long long) threads, (long long) maxThreads,
                    (long long) maxX);
            return 1;
        }
    }
    int32_t b[3];
    if (!caj_xpu_pinned_block(name, backend, b)) return 0;
    if (b[0] == bx && b[1] == by && b[2] == bz) return 0;
    cajeta_xpu_note_launch_refusal(name, backend);
    g_xpu_refusal_reason = 4;
    fprintf(stderr,
            "cajeta.xpu: [xpu-launch-refused] %s was built for block [%d, %d, %d], the one "
            "block every launch site passes, and this launch passes [%d, %d, %d]\n",
            name, b[0], b[1], b[2], bx, by, bz);
    return 1;
}
// The manifest registration count, read without the registry lock.
int64_t __cajeta_xpu_kernel_manifest_generation(void) {
    return (int64_t) __atomic_load_n(&g_xpu_manifest_gen, __ATOMIC_ACQUIRE);
}

int32_t __cajeta_xpu_cpu_kernel_level(const char* name);
const char* __cajeta_xpu_cpu_level_name(int32_t level);

// The active backend's manifest JSON as a fresh cajeta int8[] the caller owns, or NULL.
// STATIC native (no `this`); `nameArr` is an int8[] whose payload starts at +8.
void* __cajeta_xpu_kernel_manifest_json(void* nameArr, int64_t len) {
    if (!nameArr || len <= 0 || len > 255) return NULL;
    char name[256];
    memcpy(name, (const char*) nameArr + 8, (size_t) len);
    name[len] = 0;
    int backend = cajeta_xpu_active_backend();
    if (backend < 0) return NULL;

    int i, candidates = 0;
    struct cajeta_xpu_manifest* pick = NULL;
    pthread_mutex_lock(&g_xpu_cuda_lock);
    for (i = 0; i < g_xpu_manifest_count; i++) {
        if (CAJ_MANIFEST(i)->backend == backend &&
            strncmp(CAJ_MANIFEST(i)->name, name,
                    sizeof(CAJ_MANIFEST(i)->name)) == 0) {
            if (!pick) pick = CAJ_MANIFEST(i);
            candidates++;
        }
    }
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    if (!pick) return NULL;

    // Several cpu copies are one per ISA level: the resolved level's manifest is the kernel's.
    if (candidates > 1 && backend == 3) {
        const char* lvl = __cajeta_xpu_cpu_level_name(__cajeta_xpu_cpu_kernel_level(name));
        pthread_mutex_lock(&g_xpu_cuda_lock);
        for (i = 0; i < g_xpu_manifest_count; i++) {
            struct cajeta_xpu_manifest* e = CAJ_MANIFEST(i);
            if (e->backend == backend && strncmp(e->name, name, sizeof(e->name)) == 0 &&
                strncmp(e->arch, lvl, sizeof(e->arch)) == 0) {
                pick = e;
                break;
            }
        }
        pthread_mutex_unlock(&g_xpu_cuda_lock);
    } else if (candidates > 1) {
        // The device's arch token may carry a suffix ("gfx1151:xnack-") — match a prefix.
        CajetaXpuRawDevice dev;
        if (cajeta_xpu_query_raw_device(&dev) && dev.archName[0]) {
            pthread_mutex_lock(&g_xpu_cuda_lock);
            for (i = 0; i < g_xpu_manifest_count; i++) {
                struct cajeta_xpu_manifest* e = CAJ_MANIFEST(i);
                if (e->backend == backend && e->arch[0] &&
                    strncmp(e->name, name, sizeof(e->name)) == 0 &&
                    strncmp(e->arch, dev.archName, strlen(e->arch)) == 0) {
                    pick = e;
                    break;
                }
            }
            pthread_mutex_unlock(&g_xpu_cuda_lock);
        }
    }

    void* hdr = __cajeta_new_array_header(8, 1, pick->len);
    if (!hdr) return NULL;
    if (pick->len) memcpy((char*) hdr + 8, pick->json, (size_t) pick->len);
    return hdr;
}

// Is `kernelName` LAUNCHABLE on the active backend (device code and kparams registered,
// and its static shared memory within the device's limit)? Lets a route degrade instead.
// STATIC native (no `this`); `nameArr` is an int8[] whose payload starts at +8.
void* __cajeta_xpu_lookup_cpu_kernel(const char* name);

// A GPU kernel's availability by name and backend, kept until the next registration.
#define CAJ_XPU_AVAIL_SLOTS 1024
struct caj_xpu_avail {
    char name[256];
    int backend;
    unsigned gen;       // g_xpu_registry_gen when filled
    uint32_t mgen;      // g_xpu_manifest_gen when filled
    uint64_t cpuGen;    // g_cpu_level_gen when filled
    int filled;
    int ok;
};
static struct caj_xpu_avail g_xpu_avail[CAJ_XPU_AVAIL_SLOTS];

int32_t __cajeta_xpu_kernel_available(void* nameArr, int64_t len) {
    if (!nameArr || len <= 0 || len > 255) return 0;
    char name[256];
    memcpy(name, (const char*) nameArr + 8, (size_t) len);
    name[len] = 0;
    int backend = cajeta_xpu_active_backend();
    // Answer for the registry the LAUNCH consults, so a router that picks a
    // route on this and a launch that then runs it cannot disagree.
    //
    //   CPU     — one THUNK per kernel (__cajeta_xpu_lookup_cpu_kernel).
    //   Vulkan  — one SPIR-V module per kernel (cajeta_xpu_find_module).
    //   CUDA/HIP— one device MODULE per kernel too, keyed by (name, backend):
    //             cajeta_xpu_launch_{cuda,hip} does exactly this find_module
    //             lookup and prints "no registered kernel" and no-ops when it
    //             misses (launch.c). So availability IS whether that module is
    //             registered with a usable image and known params.
    //
    // The CUDA/HIP arm used to `return 1` unconditionally, on the assumption
    // "we compile every kernel". A skipped or never-declared kernel registers
    // NO module, so its launch no-opped while this said yes, and a caller read
    // back whatever was in the output buffer as an answer — a route latched on
    // a lie. Same silent-wrong-answer class the CPU arm was fixed for on
    // 2026-09-14 (a route chosen on cpu whose kernels no-opped, the engine
    // returning zeros with nothing failing).
    uint64_t h = 1469598103934665603ULL ^ (uint64_t) (uint32_t) backend;
    for (int64_t i = 0; i < len; i++) h = (h ^ (unsigned char) name[i]) * 1099511628211ULL;
    struct caj_xpu_avail* slot = &g_xpu_avail[h % CAJ_XPU_AVAIL_SLOTS];
    const unsigned gen = g_xpu_registry_gen;
    const uint32_t mgen = __atomic_load_n(&g_xpu_manifest_gen, __ATOMIC_ACQUIRE);
    const uint64_t cpuGen = g_cpu_level_gen;
    pthread_mutex_lock(&g_xpu_cuda_lock);
    if (slot->filled && slot->backend == backend && slot->gen == gen && slot->mgen == mgen
            && slot->cpuGen == cpuGen && memcmp(slot->name, name, (size_t) len + 1) == 0) {
        const int known = slot->ok;
        pthread_mutex_unlock(&g_xpu_cuda_lock);
        return known;
    }
    if (backend == CAJ_XPU_CPU) {
        // A cpu kernel that is absent or above the host's level is asked again: its refusal is said there.
        pthread_mutex_unlock(&g_xpu_cuda_lock);
        if (!__cajeta_xpu_lookup_cpu_kernel(name)) return 0;
        pthread_mutex_lock(&g_xpu_cuda_lock);
        memcpy(slot->name, name, (size_t) len + 1);
        slot->backend = backend;
        slot->gen = gen;
        slot->mgen = mgen;
        slot->cpuGen = cpuGen;
        slot->ok = 1;
        slot->filled = 1;
        pthread_mutex_unlock(&g_xpu_cuda_lock);
        return 1;
    }
    struct cajeta_xpu_module* e = cajeta_xpu_find_module(name, backend);
    int ok = (e && e->image && e->len >= 4) ? 1 : 0;
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    if (ok) {
        struct cajeta_kparams* kp = cajeta_xpu_find_kparams(name);
        if (!kp || kp->count <= 0 || kp->count > 64) ok = 0;
    }
    if (ok) {
        const uint64_t need = caj_xpu_manifest_lds(name, backend);
        const int64_t limit = caj_xpu_lds_limit();
        if (limit > 0 && need > (uint64_t) limit) {
            ok = 0;
            static char noted[32][64];
            static int nNoted = 0;
            int seen = 0;
            pthread_mutex_lock(&g_xpu_cuda_lock);
            for (int i = 0; i < nNoted && !seen; i++) seen = strncmp(noted[i], name, 63) == 0;
            if (!seen && nNoted < 32) { strncpy(noted[nNoted], name, 63); noted[nNoted++][63] = 0; }
            pthread_mutex_unlock(&g_xpu_cuda_lock);
            if (!seen)
                fprintf(stderr,
                        "cajeta.xpu: note: [xpu-kernel-unavailable] %s needs %llu bytes of shared "
                        "memory a block and this device allows %lld\n",
                        name, (unsigned long long) need, (long long) limit);
        }
    }
    pthread_mutex_lock(&g_xpu_cuda_lock);
    memcpy(slot->name, name, (size_t) len + 1);
    slot->backend = backend;
    slot->gen = gen;
    slot->mgen = mgen;
    slot->cpuGen = cpuGen;
    slot->ok = ok;
    slot->filled = 1;
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    return ok;
}

// 1 when `name` is off the active backend's targets (xpu-kernel-targets 3.1).
int32_t __cajeta_xpu_kernel_off_target(void* nameArr, int64_t len) {
    if (!nameArr || len <= 0 || len > 255) return 0;
    char name[256];
    memcpy(name, (const char*) nameArr + 8, (size_t) len);
    name[len] = 0;
    return caj_xpu_is_off_target(name, cajeta_xpu_active_backend());
}

// The wave width `name` was built at on the active backend, from its manifest, or 0
// when that backend registered no device code for it (`k.waveWidth()`, datacenter-gpus
// 3.2.0). A template kernel is asked by its bare name: its instantiations register as
// `name_<types>` and share one @Wave, so the first loaded one answers. On cpu a kernel
// registers once per ISA level, and the level it resolved to is the one that runs.
int32_t __cajeta_xpu_kernel_wave_width(const char* name, int32_t isTemplate) {
    if (!name) return 0;
    int backend = cajeta_xpu_active_backend();
    if (backend < 0) return 0;
    size_t n = strlen(name);
    char chosen[sizeof(CAJ_MANIFEST(0)->name)];
    chosen[0] = 0;
    pthread_mutex_lock(&g_xpu_cuda_lock);
    for (int i = 0; i < g_xpu_manifest_count; i++) {
        struct cajeta_xpu_manifest* e = CAJ_MANIFEST(i);
        if (e->backend != backend || !e->json) continue;
        int exact = strncmp(e->name, name, sizeof(e->name)) == 0;
        int inst = isTemplate && strncmp(e->name, name, n) == 0 && e->name[n] == '_';
        if (exact || (inst && !chosen[0])) {
            memcpy(chosen, e->name, sizeof(chosen));
            chosen[sizeof(chosen) - 1] = 0;
            if (exact) break;
        }
    }
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    if (!chosen[0]) return 0;
    const char* lvl = backend == 3
        ? __cajeta_xpu_cpu_level_name(__cajeta_xpu_cpu_kernel_level(chosen)) : NULL;
    int w = 0, found = 0;
    const char* key = "\"waveWidth\":";
    size_t kl = strlen(key);
    pthread_mutex_lock(&g_xpu_cuda_lock);
    for (int pass = 0; pass < 2 && !found; pass++) {
        for (int i = 0; i < g_xpu_manifest_count && !found; i++) {
            struct cajeta_xpu_manifest* e = CAJ_MANIFEST(i);
            if (e->backend != backend || !e->json ||
                strncmp(e->name, chosen, sizeof(e->name)) != 0) continue;
            // First pass: the resolved cpu level only. Second: any copy.
            if (pass == 0 && lvl && strncmp(e->arch, lvl, sizeof(e->arch)) != 0) continue;
            for (uint64_t j = 0; j + kl < e->len; j++)
                if (memcmp(e->json + j, key, kl) == 0) { w = atoi(e->json + j + kl); break; }
            found = 1;
        }
    }
    pthread_mutex_unlock(&g_xpu_cuda_lock);
    return w;
}

// The active backend's off-target kernels: a count, and the i-th name into an int8[]
// (payload at +8), 0 bytes past the end.
int32_t __cajeta_xpu_off_target_count(void) {
    int32_t backend = cajeta_xpu_active_backend(), n = 0;
    pthread_mutex_lock(&g_xpu_off_target_lock);
    for (int32_t i = 0; i < g_xpu_off_target_n; ++i)
        if (g_xpu_off_target[i].backend == backend) ++n;
    pthread_mutex_unlock(&g_xpu_off_target_lock);
    return n;
}

int64_t __cajeta_xpu_off_target_name(int32_t index, void* outArr, int64_t cap) {
    if (!outArr || cap <= 0 || index < 0) return 0;
    int32_t backend = cajeta_xpu_active_backend(), seen = 0;
    int64_t len = 0;
    pthread_mutex_lock(&g_xpu_off_target_lock);
    for (int32_t i = 0; i < g_xpu_off_target_n; ++i) {
        if (g_xpu_off_target[i].backend != backend) continue;
        if (seen++ != index) continue;
        len = (int64_t) strlen(g_xpu_off_target[i].name);
        if (len > cap) len = cap;
        memcpy((char*) outArr + 8, g_xpu_off_target[i].name, (size_t) len);
        break;
    }
    pthread_mutex_unlock(&g_xpu_off_target_lock);
    return len;
}
