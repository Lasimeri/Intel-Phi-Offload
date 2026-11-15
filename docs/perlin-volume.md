# The operator to reproduce: `PerlinNoise.addToVolume` of Minecraft 26.3

> Working note of 2026-11-14 17:52, written before the kernel existed. The parts listed below as not read were read later; the kernel in `src/card/mcperlin.c` is gated bit for bit against the game.

Decoded 2026-11-14 from the installed game's bytecode (`javap -p -c` of
`net.minecraft.world.level.levelgen.synth.PerlinNoise`, 378 bytecode lines; dumps under
`out/ref/`). Arguments: `(DensityBuffer buf, DensityVolume vol, double sXZ, double sY, float amp)`.

```
idx = 0
for iz in [0, sizeZ):
    Z  = wrap((double)blockZ(iz) * sXZ) + offsetZ
    kz = Mth.floor(Z);  fz = (float)(Z - (double)kz);  sz = smoothstep(fz)
    for ix in [0, sizeX):
        X  = wrap((double)blockX(ix) * sXZ) + offsetX
        kx = Mth.floor(X);  fx = (float)(X - (double)kx)
        p0 = permute(kx);  p1 = permute(kx + 1);  sx = smoothstep(fx)
        lastKy = Integer.MIN_VALUE
        for iy in [0, sizeY):
            Y  = wrap((double)blockY(iy) * sY) + offsetY
            ky = Mth.floor(Y);  fy = (float)(Y - (double)ky);  sy = smoothstep(fy)
            if ky != lastKy:
                a = permute(p0 + ky);  b = permute(p0 + ky + 1)
                c = permute(p1 + ky);  d = permute(p1 + ky + 1)
                g = permuteToGrad(a + kz);      d000 = g.dotXz(fx,     fz);      y000 = (float)g.y()
                g = permuteToGrad(c + kz);      d100 = g.dotXz(fx - 1, fz);      y100 = (float)g.y()
                g = permuteToGrad(b + kz);      d010 = g.dotXz(fx,     fz);      y010 = (float)g.y()
                g = permuteToGrad(d + kz);      d110 = g.dotXz(fx - 1, fz);      y110 = (float)g.y()
                g = permuteToGrad(a + kz + 1);  d001 = g.dotXz(fx,     fz - 1);  y001 = (float)g.y()
                g = permuteToGrad(c + kz + 1);  d101 = g.dotXz(fx - 1, fz - 1);  y101 = (float)g.y()
                g = permuteToGrad(b + kz + 1);  d011 = g.dotXz(fx,     fz - 1);  y011 = (float)g.y()
                g = permuteToGrad(d + kz + 1);  d111 = g.dotXz(fx - 1, fz - 1);  y111 = (float)g.y()
                lastKy = ky
            v = lerp3(sx, sy, sz,
                      d000 + y000 * fy,        d100 + y100 * fy,
                      d010 + y010 * (fy - 1),  d110 + y110 * (fy - 1),
                      d001 + y001 * fy,        d101 + y101 * fy,
                      d011 + y011 * (fy - 1),  d111 + y111 * (fy - 1))
            buf.values[idx] += amp * v;  idx += 1
```

`blockA(i) = minBlockA + i * stepBlockA`; the index equals `y + (x + z * sizeX) * sizeY`.

Helpers, operation order exactly as the bytecode has it (float32, no fused multiply-add):

- `smoothstep(t) = ((t * t) * t) * ((t * ((t * 6) - 15)) + 10)`
- `lerp(a, b, c) = b + a * (c - b)`
- `lerp2(a1, a2, x00, x10, x01, x11) = lerp(a2, lerp(a1, x00, x10), lerp(a1, x01, x11))`
- `lerp3(a1, a2, a3, x000, x100, x010, x110, x001, x101, x011, x111)
   = lerp(a3, lerp2(a1, a2, x000, x100, x010, x110), lerp2(a1, a2, x001, x101, x011, x111))`
- `Mth.floor(d) = (int)Math.floor(d)`; `permute(i) = perms[i & 255] & 255`
- `wrap(d) = d` inside `[-HALF_ROUND_OFF, HALF_ROUND_OFF)` (`ROUND_OFF` = 33554432)

Not read yet: `permuteToGrad`, `Gradient.dotXz`'s operation order, `wrap` outside the window,
`NoiseStack.addToVolume` (how layers scale their arguments), `DensityBuffer.addTo`.

The point sampler `get(x, y, z)` uses `Gradient.dot`, the volume form `dotXz` plus `y()`: their
rounding may differ, so the card kernel copies the volume form and is gated against it.
