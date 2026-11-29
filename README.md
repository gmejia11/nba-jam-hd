# NBA JAM (iOS 1.1.71) — PS Vita port

Port no oficial de **NBA JAM by EA SPORTS** (versión iOS 1.1.71, plantillas 2014-15) a PS Vita. El ejecutable
ARMv7 original de iOS corre de forma nativa en la consola mediante un loader de Mach-O que implementa las partes de
iOS que el juego usa (Objective-C, UIKit, Foundation, GLKit, OpenGL ES 2 sobre vitaGL, audio, libc++...).

**El loader de Mach-O está basado en [ios-loader-boilerplate](https://github.com/MetalSyntax/ios-loader-boilerplate)
de [MetalSyntax](https://github.com/MetalSyntax).** Si te gusta este port, apoya su trabajo:
[Ko-fi](https://ko-fi.com/metalsyntax) · [PayPal](https://paypal.me/MetalSyntax).

> **Este repositorio no contiene ningún archivo del juego.** Necesitas tu propia copia, obtenida legalmente y
> desencriptada, de la IPA de NBA JAM 1.1.71 (slice armv7). NBA JAM, EA SPORTS y NBA son marcas de sus
> respectivos dueños; este proyecto no está afiliado ni respaldado por Electronic Arts ni por la NBA.

Unofficial PS Vita port of the iOS version of NBA JAM. No game files are included: you need your own legally
obtained, decrypted copy of the 1.1.71 IPA.

<p align="center"><a href="#instalación">Instalación</a> · <a href="#controles-en-partido">Controles</a> ·
<a href="#problemas-conocidos">Problemas conocidos</a> · <a href="#créditos">Créditos</a></p>

## Aviso

Este proyecto no contiene código, ejecutables ni recursos originales del juego. Solo incluye el loader y los
parches propios. Para jugar necesitas tu propia copia legal del juego; no se distribuye ni se distribuirá
ningún archivo del juego.

## Capturas

<img src="screenshot/2026-11-29-015036.jpg" width="480">
<img src="screenshot/2026-11-29-015044.jpg" width="480">
<img src="screenshot/2026-11-29-015205.jpg" width="480">
<img src="screenshot/2026-11-29-015216.jpg" width="480">
<img src="screenshot/2026-11-29-015449.jpg" width="480">

## Estado

- Partidos a ~58-60 fps en consola, audio, menús y mando completos.
- Controles con los botones de la Vita (el esquema de mando del juego, el mismo de la versión Android).
- Plantillas 2014-15, 245 jugadores.

## Requisitos

- PS Vita / PS TV con HENkaku o h-encore + Ensō (firmware 3.60 / 3.65 recomendado).
- [kubridge](https://github.com/TheOfficialFloW/kubridge) (`ur0:tai/kubridge.skprx` bajo `*KERNEL`).
- `libshacccg.suprx` extraído con [ShaRKBR33D](https://github.com/Rinnegatamante/ShaRKBR33D).
- Opcional: [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) (`*KERNEL`): el port usa el 4º núcleo para
  los hilos de fondo si está instalado.
- Tu IPA desencriptada de NBA JAM 1.1.71. Solo esa versión funciona: el SHA-1 del ejecutable
  `Payload/NBAJam.app/NBAJam` debe ser `d0820f5bad09a14b7453d6ef6bc7d2ceb662fa4e`.

## Instalación

1. Prepara la carpeta de datos a partir de tu IPA (Python 3):
   ```sh
   python3 -I tools/prepare_from_ipa.py "NBA_JAM_1.1.71.ipa"
   ```
   Se crea `ux0_data/nbajamhd/` (incluye `res/audio.pak`, que evita pausas al cargar sonidos).
2. Copia `ux0_data/nbajamhd/` a `ux0:data/nbajamhd/` en la Vita (VitaShell USB/FTP o
   `python3 -I tools/deploy_data.py --ip <ip de la vita>`).
3. Instala el `.vpk` (de [Releases](../../releases) o compílalo como se indica abajo).
4. Primera carga lenta: los shaders se compilan la primera vez y quedan en caché.

## Controles (en partido)

| Botón | Acción |
|---|---|
| Stick izquierdo / cruceta | Mover |
| ✕ | Pase |
| □ | Tiro (mantener para saltar, soltar para tirar / taponar) |
| ○ | Robo / empujón (con balón: giro) |
| △ | Especial |
| R | Turbo |
| L | Codazo (segundo botón de turbo del juego) |
| L + R | Alley-oop asistido (pase y luego tiro) |
| Stick derecho | Tiro (arriba salta, al soltar tira) |
| START | Pausa |

Alley-oop manual: sin el balón, corre hacia el aro y pulsa tiro.

En los menús: cruceta / stick para moverse, ✕ aceptar, ○ atrás, L / R cambiar de equipo.

Todo se puede cambiar en `ux0:data/nbajamhd/config.txt` (`shoot=square`, `turbo=r`, combinaciones con `+`...),
junto con `resolution` (1.0-2.0), `screen` (fill / original) y `core3` (auto / off).

## Compilar

Requiere [VitaSDK](https://vitasdk.org/) (con vitashark, mathneon, freetype, libpng, zlib, bzip2 y kubridge).

```sh
cmake -S . -B build
cmake --build build -j8          # -> build/nbajamhd.vpk
```

vitaGL está incluido en `vendor/vitaGL` (con cambios locales, ver `vendor/vitaGL/VENDORED.md`) y se compila solo.

## Problemas conocidos

- La primera carga de los menús y del primer partido es lenta (compilación de shaders).
- El menú de pausa va a unos 43 fps (en partido, 58-60).
- Funciones online / multijugador, tienda y servicios de EA no funcionan.
- En Vita3K llegan los menús, pero los partidos no están probados allí: usa la consola.

## Cómo está hecho

- `source/patch.c`: todo lo específico de NBA JAM (hooks por dirección, controles, caché de PNG...).
- El resto de `source/` es el loader genérico de iOS → Vita; ver [TEMPLATE.md](TEMPLATE.md) (pasos, herramientas
  y lecciones aprendidas) y [TEMPLATE_README.md](TEMPLATE_README.md) (módulos).
- `tools/`: preparación de datos, empaquetado de directorios grandes, análisis de crash dumps, LiveArea.

Mejoras de rendimiento destacadas: frame pacing preciso de GLKit, caché de bloques y de archivos pequeños,
`audio.pak` con precarga en segundo plano de efectos y música, caché de PNG decodificados, hilos de fondo fuera
del núcleo del juego (y en el 4º núcleo con CapUnlocker).

## Créditos

- **[MetalSyntax](https://github.com/MetalSyntax)**, autor del loader de Mach-O
  [ios-loader-boilerplate](https://github.com/MetalSyntax/ios-loader-boilerplate) ("iOS Mach-O Loader
  Boilerplate for PS Vita"), la base de este port: carga de Mach-O, emulación de libc / pthreads de Darwin,
  AudioSession, decodificador CgBI y herramientas. Su boilerplate se basa en la arquitectura de Inotia2-vita y es
  el equivalente iOS de soloader-boilerplate. Apoya al autor: [Ko-fi](https://ko-fi.com/metalsyntax) ·
  [PayPal](https://paypal.me/MetalSyntax).
- **[Rinnegatamante](https://github.com/Rinnegatamante)**: [vitaGL](https://github.com/Rinnegatamante/vitaGL)
  (LGPL-3.0, `vendor/vitaGL/COPYING.LESSER`), [vitaShaRK](https://github.com/Rinnegatamante/vitaShaRK),
  [ShaRKBR33D](https://github.com/Rinnegatamante/ShaRKBR33D) y
  [soloader-boilerplate](https://github.com/Rinnegatamante/soloader-boilerplate).
- **[TheFloW](https://github.com/TheOfficialFloW)**: [kubridge](https://github.com/TheOfficialFloW/kubridge) y HENkaku.
- **[GrapheneCt](https://github.com/GrapheneCt)**: [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker)
  (opcional, 4º núcleo).
- **[VitaSDK](https://vitasdk.org/)** y sus librerías: FreeType, libpng, zlib, bzip2,
  [math-neon](https://github.com/andrepuschmann/math-neon).
- **SQLite** (dominio público, `vendor/sqlite`) y la librería matemática **Cephes** de Stephen L. Moshier
  (seno / coseno rápidos).
- **[elliencode](https://github.com/elliencode)**: [nba-jam-psv](https://github.com/elliencode/nba-jam-psv),
  el port de la versión Android (4.00.80), usado como referencia: esquema de mando, comparación de funciones con
  los símbolos de Android y soluciones del mismo motor. Y a quienes él acredita: TheFloW (loader de .so) y
  [gl33ntwine](https://github.com/v-atamanenko) (SoLoBoP).
- **Electronic Arts / Bight Games**: NBA JAM. El juego y sus recursos son propiedad de sus dueños.
- Port: **[gmejia11](https://github.com/gmejia11)**, con ayuda de Claude (Anthropic).

## Licencias

- vitaGL: LGPL-3.0 (código fuente incluido en `vendor/vitaGL`).
- ios-loader-boilerplate no tiene archivo de licencia: su uso aquí depende del permiso de su autor (MetalSyntax).
- No subas nunca archivos del juego (IPA, `ux0_data/`, recursos extraídos) a este repositorio.
