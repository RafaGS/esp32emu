# Adaptación del controlador Linux a Waveshare UART

## Estado

- Fecha de referencia: 2026-12-22.
- Fases aceptadas: LC.5.1 a LC.5.3-C3 y LC.5.4.1-R.
- Estado: desarrollo integrado, pendiente de validación física.
- Versión original y metadatos actuales del paquete: 1.1.0.
- Licencia: MIT, Rafa Gomez.
- Rama: waveshare de esp32emu.
- Baseline de integración: 3bbc5e07aab2e258fa71d6127f5514cfd536150f.
- Baseline firmware esp32emu: 18c646ca70a787f998c2136eca4fd2bf6464f8f2.
- Baseline ESP32Mac3: 3d4a20d2002f04853a9fb18de9a20eeda2c769af.

## Motivo

El controlador original utilizaba el puerto USB Serial/JTAG.
En el firmware Waveshare de referencia, la consola se encuentra en UART0.

Ambas interfaces USB pueden aparecer como ttyACM.
Por tanto, el nombre del nodo no identifica el tipo de transporte.

## Perfiles

| Perfil | VID/PID | Baudios | DTR | RTS |
|---|---|---:|---|---|
| Waveshare UART | 1A86:55D3 | 921600 | False | False |
| USB Serial/JTAG | 303A:1001 | 115200 | True | False |

Configuración común: timeout de lectura 0.2 s, escritura 2 s,
separador LF y retardo entre comandos de 0.1 s.

Los perfiles reutilizan las configuraciones originales de TransportConfig.
La clasificación identifica el adaptador USB, no el firmware conectado.

## Arquitectura

    MainWindow
        |
        +-- discovery.py
        |     Metadatos USB y agrupación por ruta canónica
        |
        +-- configuration.py
        |     Resolución explícita de parámetros
        |
        +-- ConnectionManager.connect_device()
                |
                +-- SerialClient (worker)
                        |
                        +-- PySerialTransport.open()
                                |
                                +-- Preflight
                                |     Nueva enumeración
                                |     revalidation.py
                                |     Nueva resolución
                                |
                                +-- Apertura serie

DEMO conserva ConnectionManager.connect() y Mac3Simulator.
El camino histórico connect() sigue disponible, pero la interfaz
física emplea exclusivamente connect_device().

## Selección y revalidación

- Se agrupan rutas por resolución canónica, nunca por VID/PID o serial.
- Los metadatos ausentes no se inventan.
- Las contradicciones de identidad impiden resolver el transporte.
- Se consideran aliases by-id y by-path de nodos enumerados.
- Una selección anterior se conserva si las observaciones son coherentes.
- Una selección invalidada no se sustituye por otro candidato.
- Con varias rutas candidatas puede requerirse selección manual.
- La interfaz prefiere by-id al construir una opción manual para
  un dispositivo que dispone de ese alias.
- Un dispositivo desconocido permanece bloqueado en la interfaz gráfica.
- La API permite configuración manual explícita para hardware desconocido.
- No hay fallback automático a otro puerto o perfil.

## Apertura y estados

La configuración se aplica al objeto PySerial antes de abrir el puerto.
Se utiliza exclusive=True.

El preflight se ejecuta en el worker antes de open().
Si falla, no se abre el puerto. El cliente informa del error y finaliza.

CONNECTED significa transporte abierto, no identidad de firmware confirmada.
La apertura incluye el drenaje de recepción original y exige una frontera
de recepción silenciosa antes de admitir operaciones.

La captura y las entradas conservan su semántica original.
No hay confirmación individual de entrega de teclado o ratón.

## Verificación automatizada

- Entorno: Arch Linux, titan, Python 3.14.10.
- LC.5.3-C2: 181 pruebas superadas.
- LC.5.3-C3: 196 pruebas superadas.
- LC.5.4.1-R: 196 passed in 1.91s.
- Fallos: 0.
- Omitidas: 0.

La revisión LC.5.4.1-R reforzó tres pruebas:

1. Sesión simulada sostenida en CONNECTED,
   sondeo y cierre cooperativo sin ERROR.
2. Resolución UNUSABLE ante una identidad contradictoria.
3. Orden exacto preflight, apertura y drenaje de recepción.

Las pruebas utilizan simuladores, mocks o puertos falsos.
No constituyen validación física de Waveshare UART.

## Limitaciones

- VID/PID identifica el adaptador USB y no identifica el firmware.
- Una observación USB no constituye una identidad física permanente.
- Persiste una ventana temporal entre revalidación y apertura.
- Abrir un puerto puede producir efectos físicos, incluido un reset.
- El modo exclusivo no elimina todos los posibles conflictos externos.
- No se ha certificado Python 3.11 en ejecución real.
- No se ha generado un wheel actualizado.
- No se certifica el uso en producción.

## Validación física pendiente: LC.6

1. LC.6.1: apertura y cierre de UART supervisados.
2. LC.6.2: verificación de identidad del firmware mediante EMUINFO.
3. LC.6.3: captura de pantalla RGB565.
4. LC.6.4: teclado, modificadores y ratón.
5. LC.6.5: desconexión, reconexión y estabilidad.

Esta lista es un plan de validación, no un registro de pruebas superadas.
La verificación de identidad mediante EMUINFO no está implementada
como negociación automática de esta interfaz gráfica.

No se requieren modificaciones de ESP32Mac3, ESP32-C6 ni del firmware
esp32emu para consolidar esta fase de adaptación Linux.
