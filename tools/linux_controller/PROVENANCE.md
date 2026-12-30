# Procedencia

- Autor: Rafa Gomez.
- Licencia del controlador: MIT.
- Versión original: 1.1.0.
- Fecha de integración: 2026-12-21.
- Origen: `[local source checkout; absolute path omitted]`.
- ZIP original SHA-256: `49ccd5e4c53307ca5b41ee815092bb9fbfe79a7f3bb3db02362dca4388f1b2ca`.
- Wheel original SHA-256: `1a7664fba8546365ffc59a292928c78656fee3fe659bad1b9325839f67d52825`.
- Huella canónica de los 49 archivos: `572c617030a49c9dd46839bac6013a23b26feedebd3ee7d10987c666c8d0d675`.

La huella se calcula ordenando lexicográficamente las rutas relativas de los 49 archivos. Para cada archivo se escribe su SHA-256 hexadecimal, dos espacios, la ruta relativa y un LF. La huella publicada es el SHA-256 de la concatenación UTF-8 de esas líneas.

La importación se registró originalmente en el commit `f08a43c2608a8bf0035e005accb40a8c654f75df`, sobre el baseline de esp32emu `18c646ca70a787f998c2136eca4fd2bf6464f8f2` y el baseline de ESP32Mac3 `3d4a20d2002f04853a9fb18de9a20eeda2c769af`.

Referencia: auditorías LC.3 y LC.4.

El transporte original requiere adaptación al firmware actual Waveshare, que utiliza UART. Esta importación no ha recibido validación física. No se afirma que el controlador haya recuperado su funcionamiento.
