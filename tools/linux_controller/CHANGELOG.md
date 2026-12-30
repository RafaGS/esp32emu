# Cambios

## Sin publicar · Adaptación Waveshare UART

- Descubrimiento serie mediante metadatos USB y rutas canónicas.
- Agrupación de aliases by-id y by-path.
- Detección de contradicciones de identidad.
- Perfiles Waveshare UART a 921600 baudios y USB Serial/JTAG a 115200.
- Selección independiente de la numeración ttyACM.
- Revalidación antes de la apertura dentro del worker serie.
- Integración de connect_device() en la interfaz.
- Conservación de la ruta histórica DEMO.
- Sin cambios en dependencias, firmware ni protocolo Mac3.
- LC.5.4.1-R: 196 pruebas superadas, sin fallos ni omisiones.
- Pendiente de validación física LC.6.
- Todavía no se modifica el número de versión ni se publica un paquete.

## 1.1.0 · Look & Feel minibots

### LF.7 · Consolidación

El usuario confirmó LF.2–LF.5 en Cinnamon X11 y LF.6.1–LF.6.2 en Waveshare,
incluido el teclado virtual español. Se consolidan la documentación y los
paquetes sin cambios de código ni de protocolo. Texto US mantiene sus
reglas y límites. Los paquetes 1.0.0 conservan su propio manifiesto.

### Funciones de la versión

- UI-001. Preselección de ttyACM1 y conservación de la elección al actualizar.
- UI-002. ES ISO inicial y US ANSI intercambiables. Liberación antes del cambio.
  La posición ISO usa el código Mac 0A. El comando T conserva sus reglas US.
- UI-003 y UI-007. Tres categorías cromáticas, leyendas Shift pequeñas,
  relieve, sombras, estados de puntero, pulsación y modificadores.
- UI-004 y UI-005. Sistema, Claro y Oscuro con consulta periódica del escritorio.
- UI-006. Estado inferior permanente y enlace by minibots.
- UI-008. Preferencias JSON versionadas y reemplazo atómico en la ruta XDG.
- Se mantienen la negociación XI 2.2, el cierre cooperativo y el protocolo
  de la versión anterior. Sin dependencias nuevas.

## 1.0.0 · Baseline V6

Conexión, perfil Mac3, teclado US, MousePad XI 2.2, capturas, visor y demo.
Se conservan los paquetes consolidados y su manifiesto SHA256SUMS.
