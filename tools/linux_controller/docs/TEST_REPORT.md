> **DOCUMENTACIÓN HISTÓRICA 1.1.0**
>
> Este documento conserva la información del controlador original.
> Sus resultados no certifican la adaptación Waveshare UART.
> Consulta el [estado actual](WAVESHARE_UART.md).

# Informe de pruebas 1.1.0

## LF.7 · Verificación final del wheel instalado

**113 pruebas correctas, 0 fallidas, 0 omitidas** en 1,47 s con Python
3.14.10 y Xvfb a 1440 × 1000. Ruff y pip check sin errores. La ejecución
inicial en el sandbox no pudo acceder a Xvfb y omitió tres pruebas. Se
repitió la batería completa con pantalla virtual autorizada. Se aislaron las
preferencias mediante XDG_CONFIG_HOME temporal. Solo se usaron el simulador
y un pseudoterminal. No se accedió a ningún puerto físico.

Tras instalar el wheel regenerado en .venv sin dependencias ni acceso al
índice, se ejecutó la batería en modo aislado para importar la instalación.

```bash
XDG_CONFIG_HOME="$(mktemp -d)" xvfb-run -a -s "-screen 0 1440x1000x24" .venv/bin/python -I -B -m pytest --import-mode=importlib -rs --tb=short
ruff check --no-cache mac3_controller tests
.venv/bin/python -m pip check
.venv/bin/mac3-controller --help
```

Se contrastaron los 25 módulos locales con los del ZIP y wheel 1.1.0
recibidos, cuyo SHA256 se verificó antes del cierre. Los 25 archivos
instalados son idénticos byte a byte. Las 30 entradas del wheel regenerado
conservan el contenido del anterior, incluidos los metadatos de distribución.
Se verificaron RECORD, los imports y la ayuda del ejecutable. El SHA256
del contenedor cambia al reconstruirlo con fechas normalizadas.

**Evidencia aportada por el usuario.** LF.2 confirmó apariencia y ergonomía,
LF.3 los tres temas y cambios del escritorio, LF.4 ES/US, liberaciones y
persistencia, y LF.5 el pie, enlace y redimensionamiento. LF.6.1 confirmó
la conexión y regresión funcional en Waveshare y LF.6.2 el teclado español.
Codex no ejecutó esas pruebas físicas. Véase [el detalle](HARDWARE_VALIDATION.md).
La prueba de teclado español no amplía el repertorio de Texto US.

## Punto de partida de 1.1.0

Antes de editar se comprobó SHA256SUMS de 1.0.0 con ambos paquetes correctos.
La ejecución inicial dio 73 pruebas correctas y una omitida por falta de display.
Los fuentes del ZIP coincidían con los del directorio de trabajo.

## Resultados de 1.1.0

Linux, Python 3.14.10. Batería original preservada y 39 casos añadidos.
Sin display se ejecutaron 110 casos con éxito y tres se omitieron.
Con Xvfb a 1440 × 1000 se ejecutaron **113 pruebas correctas, 0 fallidas,
0 omitidas**. Ruff y pip check correctos. Los ensayos de puerto utilizaron
simulador y pseudoterminal. Las preferencias se aislaron en rutas temporales.

- tests/test_appearance.py comprueba selección serie, detección, fallos y
  timeout de gsettings, monitor y persistencia atómica.
- tests/test_layouts.py contrasta posiciones y categorías. Comprueba el
  último lease de Shift compartido y el bloqueo durante captura.
- tests/test_desktop_ui.py usa Tk y la demo. Se ejercitaron clics generados
  en el panel, liberación tras pérdida de foco simulada, cambio ES/US,
  persistencia, pie y redimensionamiento. El navegador fue sustituido por
  un doble de prueba. Se cambió el tema con Shift mantenido y durante una
  recepción suspendida mediante una barrera. Los bytes de imagen no cambiaron.
- La primera prueba de foco intentó observar un key-up antes de que el
  key-down saliera de la cola. Se corrigió la prueba para esperar la transmisión
  inicial. La invalidación anterior a la transmisión sigue cubierta aparte.
- Se preservaron las regresiones de negociación XI 2.2 y de cierre. No se
  comprobó la entrega de eventos del ratón físico ni se cambió el tema real.

Reproducción desde la raíz con un entorno de prueba instalado y Xvfb disponible:

```bash
XDG_CONFIG_HOME="$(mktemp -d)" xvfb-run -a -s "-screen 0 1440x1000x24" .venv/bin/python -m pytest -rs
ruff check --no-cache mac3_controller tests
.venv/bin/python -m pip check
```

Las [capturas ES](images/demo-es-dark.png) y [US](images/demo-us-light.png)
proceden de la pantalla virtual y el patrón sintético. Se inspeccionaron
visualmente. El usuario confirmó después la prueba interactiva en Cinnamon.

## Verificación de entrega 1.1.0

Dos ejecuciones de Xvfb mostraron un timeout al iniciar un worker simulado
después de las pruebas Tk. Se añadió limpieza de objetos Tcl en el hilo de
pruebas después de destruir las ventanas. Dos repeticiones completas posteriores
pasaron sin modificar los plazos del worker. Se preservaron todos los archivos
de prueba de 1.0.0 byte a byte.

Se instaló el wheel 1.1.0 en .venv sin acceso al índice. Se comprobaron
los hashes RECORD y los 25 módulos instalados frente a los fuentes, la
sintaxis de Python 3.11 y la ayuda del ejecutable. Con el wheel en modo
aislado y sin display pasaron 110 pruebas y se omitieron tres gráficas.
No se ejecutó Python 3.11 real.

## Histórico de 1.0.0

Linux, Python 3.14.10. Scaffold en la raíz y 10 pruebas iniciales correctas.
Tras A pasaron 12, B 13, C y D 21, E 24, F y G 37. D se verificó conjuntamente
con los motores en E. La ejecución inicial de V6 reprodujo 58 correctas y 1 omitida.

## Ejecución automatizada V6

**73 pruebas correctas, 1 omitida y 0 fallidas**. Ruff y pip check sin errores.
Se añadió cobertura específica en tests/test_pointer.py con 13 casos.
Comprueban la petición explícita XI 2.2, rechazo de versiones inferiores,
cierre por error, máscaras y valores FP3232 positivos, negativos y diagonales,
fracciones entre ciclos, orden de botones y liberación durante suspensión.
Son eventos sintéticos y dobles de prueba. No miden entrega del servidor X11.

Los otros dos casos nuevos cubren reconexión simulada después de un volcado
truncado y la carrera de cierre. Esta última prueba falló antes de la corrección
porque destroy se adelantó al aviso final. Tras la corrección pasa.

## Evidencia interactiva y revisión

El usuario confirmó Cinnamon X11, demo y V5.1–V5.10, incluido MLC-001
corregido con XI 2.2. Véase [el registro](HARDWARE_VALIDATION.md).
La revisión interna está en [estado](IMPLEMENTATION_STATUS.md).
No hubo auditoría de Carbon ni nuevas pruebas físicas durante V6.

## Entorno y reproducción

El primer entorno local heredaba paquetes del host. Se aislaron después en
.venv copias locales de las distribuciones disponibles y sus dependencias
de ejecución y pruebas. No se instaló nada en el sistema. PySerial 3.5,
Pillow 13.0.0, python-xlib 0.33 y pytest 9.2.0. El método normal para un
entorno nuevo figura en el README.

```bash
.venv/bin/python -m pytest -rs
.venv/bin/python -m pip check
ruff check --no-cache mac3_controller tests
python -m pip wheel --no-build-isolation --no-deps --no-index --no-cache-dir -w dist .
.venv/bin/python -m pip install --no-index --no-deps --force-reinstall dist/mac3_linux_controller-1.0.0-py3-none-any.whl
.venv/bin/mac3-controller --help
```

La construcción offline usa setuptools y wheel ya disponibles en el host.
Se comprobaron los imports del wheel en modo aislado y la sintaxis con la
gramática de Python 3.11. Falta ejecutar la batería con Python 3.11 real.

## Cobertura comprobada

- Modelos, eventos anidados, observadores fallidos, separadores, transiciones,
  FIFO, saturación, reserva, bloqueo de perfil, generaciones y datos residuales.
- Escrituras fragmentadas, parciales y sin progreso, errores de apertura,
  pérdida en lectura, cierre fallido y desconexión durante apertura. PySerial
  probado contra un par os.openpty con respuesta sintética. Ningún puerto físico.
- Leases compartidos, combos, revocación de pares en cola, pérdida de foco,
  liberaciones transmitidas o inciertas, texto, mapeo, coalescencia y clics.
- Captura byte a byte, CRLF, logs, padding, dimensiones, límites, repeat,
  corrupción, truncamiento, timeout y falta de terminador. Barreras Event
  detienen la recepción para probar exclusividad con liberaciones, cancelación,
  cierre y error. Un volcado fallido impide escrituras posteriores en esa sesión.
- Comparación histórica anterior a V6 con la función write_png aislada de emu_console.py.
  Coincidencia exacta de tamaño y bytes RGB en 1×1, 49×13 con repeat 2,
  640×480 y 1280×1280. Sin ejecutar el CLI del firmware.
- Lógica del atajo con foco y posición simulados, conversión XI2 FP3232 y
  guardado PNG real con diálogo sustituido. test_demo_tk se omite porque
  Tk no puede conectar a :0. La CLI acepta --demo pero la ventana no pudo
  abrirse. La ejecución automatizada V6 no verificó la interacción gráfica real.

Se preservaron los cambios preexistentes del runtime y referencias. Se
compararon los estados Git en modo de lectura antes y después. Esta comparación
detecta cambios de estado de rutas, no verifica cada byte de archivos ya
modificados. No se compiló firmware, no se cambió su configuración y no
se realizaron commits.

