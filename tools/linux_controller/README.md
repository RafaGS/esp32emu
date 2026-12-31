# Linux Controller 1.2.0rc5

Candidato de publicación para ESP32EMU / Waveshare ESP32-P4. La distribución
Python conserva el nombre mac3-linux-controller y el módulo mac3_controller.

## Alcance

RC5 incorpora selección automática de perfil a partir de la identidad EMUID
del firmware. Se ha cualificado el funcionamiento físico del candidato
sobre Waveshare con ESP32Mac3, con teclado, ratón, reconexión, capturas e
información. El único perfil real registrado y cualificado es Mac3.
Otros emuladores requieren perfiles propios y cualificación independiente.
La arquitectura y sus pruebas sintéticas no equivalen a compatibilidad
física con ESP32AMI, ESP32PCW u otros emuladores.

La entrada explícita es `linux-controller-auto`. El comando
`linux-controller` conserva la entrada de identidad seleccionada de RC4,
y `mac3-controller` conserva la interfaz histórica. No hay fallback
silencioso en la identificación automática. Si la identidad no corresponde
a un perfil registrado y admitido, no se activa la entrada.

## Instalación local en Linux

Python 3.11 o posterior con Tkinter, X11/XInput 2.2, acceso libusb al dispositivo
y permisos del sistema adecuados. Prueba física anterior en Cinnamon X11,
Python 3.14.10. No ejecutar la aplicación como root.

Desde tools/linux_controller:

    python -m venv .venv
    .venv/bin/python -m pip install '.[test]'
    .venv/bin/linux-controller

El comando linux-controller utiliza el transporte USB gestionado estricto.
La distribución anterior mantiene el comando mac3-controller, incluida su
opción --demo, como interfaz histórica independiente. No se ha cualificado
de nuevo el transporte físico legacy; no debe confundirse con el modo RC4.

## Firmware y uso

Para el perfil gestionado se necesita firmware construido con el runtime
ESP32EMU actualizado y CONFIG_EMU_HID_FIRMWARE_IDENTITY=y. Consultar el
perfil opt-in de placa sdkconfig.managed-usb-identity.defaults. No se
habilita este modo en los defaults comunes.

### Configuración del firmware (Waveshare, consumidor esp32mac3)

En un directorio de compilación independiente, disponer los checkouts
`esp32emu` (esta revisión) y `esp32mac3` como hermanos. El consumidor
cualificado corresponde a la revisión
`3d4a20d2002f04853a9fb18de9a20eeda2c769af`.
Usar ESP-IDF 5.5.6 y las dependencias del lock Waveshare de ese consumidor.
Con el entorno IDF activado, desde el directorio padre de esos checkouts:

    export ESP_IDF_VERSION=5.5.6
    board=esp32emu/boards/waveshare_esp32_p4_wifi6_dev_kit
    printf '\n' >> "$board/sdkconfig.defaults"
    cat "$board/sdkconfig.managed-usb-identity.defaults" >> "$board/sdkconfig.defaults"
    idf.py -C esp32mac3 -B "$PWD/build-managed-identity" -DIDF_TARGET=esp32p4 -DSDKCONFIG="$PWD/build-managed-identity/sdkconfig" reconfigure
    idf.py -C esp32mac3 -B "$PWD/build-managed-identity" -DIDF_TARGET=esp32p4 -DSDKCONFIG="$PWD/build-managed-identity/sdkconfig" build

Realizar la concatenación solo una vez, en una copia de trabajo desechable.
No modificar los defaults del checkout principal. Verificar en el sdkconfig
generado que EMU_BOARD_WAVESHARE, USJ_ENABLE_USB_SERIAL_JTAG,
EMU_HID_MANAGED, EMU_HID_USB_ONLY_TRIAL, EMU_HID_COMBINED_STAGING,
EMU_HID_GUEST_TOUCH_TRIAL y EMU_HID_FIRMWARE_IDENTITY están habilitados
y CODEC_I2C_BACKWARD_COMPATIBLE está deshabilitado. La cualificación previa
usó el entorno IDF Waveshare 5.5.6 con sus parches SDMMC; esta receta no
garantiza identidad binaria con un IDF o dependencias diferentes.
No ejecutar flash como parte de esta comprobación.
 USB Serial/JTAG de Espressif
303A:1001 para el control; el puente USB-UART 1A86:55D3 es una interfaz
distinta y no se utiliza para la entrada gestionada.

Seleccionar el dispositivo compatible y pulsar Conectar. La identidad
EMUID v1, el proyecto esp32mac3, el nonce y el boot_id vinculado al token HID
deben validarse antes de activar la entrada. No hay fallback silencioso.
La identidad verifica consistencia y frescura, no autenticación criptográfica.

- Teclado virtual/físico, SHIFT/CTRL/ALT/CMD one-shot, CAPS y CLEAR.
- MousePad: clic para capturar, desplazamiento relativo y clic primario.
  Esc libera la captura. El clic secundario no está cualificado.
- Capturar: framebuffer del emulador. Capturar LCD: panel completo.
  Información: estado. Estas operaciones suspenden las entradas y rotan
  la sesión; esperar al final antes de reanudar las entradas.
- Desconectar antes de cerrar si es posible. El cierre ordenado espera
  confirmación END y devuelve la interfaz USB al sistema.
- Tema del sistema Cinnamon/GNOME, claro u oscuro.
- Settings: ~/.config/mac3-controller/settings.json o bajo XDG_CONFIG_HOME.

Los ACK del ratón confirman el retorno del callback, no un movimiento
observable del invitado. Si se desconecta físicamente o hay fallo de
liberación, comprobar el equipo antes de reconectar.

La cualificación física explícita requiere fijar la serie USB exacta en
LINUX_CONTROLLER_QUALIFICATION_SERIAL; no se incluye una serie particular.
El modo linux-controller normal no depende de esa variable. No se deben
publicar las trazas de entradas, capturas ni identificadores físicos.

## Pruebas

Los tests nativos se compilan desde el checkout actual con un compilador C11
para Linux y pthreads. Desde tools/linux_controller:

    native_dir=$(mktemp -d)
    ./build-native-tests.sh "$native_dir"
    "$native_dir/test_hid_dispatch_integration"
    HID_RUNTIME_LIBRARY="$native_dir/libhid_runtime_interop.so" .venv/bin/python -m pytest

No se necesita una biblioteca histórica. No omitir tests ni usar bibliotecas
de otra revisión. El fixture nativo ejercita la ruta de teclado y no sustituye
la cualificación del ratón, táctil o firmware sobre la placa física.

Documentación original (histórica):
[Arquitectura](docs/ARCHITECTURE.md) · [Protocolo](docs/PROTOCOL_MAC3.md) ·
[Estado](docs/IMPLEMENTATION_STATUS.md) · [Pruebas](docs/TEST_REPORT.md) ·
[UART](docs/WAVESHARE_UART.md).

Licencia y procedencia: LICENSE y PROVENANCE.md.
