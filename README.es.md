# Bosch eBike Smart System – Integración para Home Assistant

[![hacs_badge](https://img.shields.io/badge/HACS-Custom-41BDF5.svg)](https://github.com/hacs/integration)
[![HA Version](https://img.shields.io/badge/Home%20Assistant-2024.1%2B-blue.svg)](https://www.home-assistant.io/)

> [Deutsch](README.md) | [English](README.md#english) | [Nederlands](README.nl.md) | [Français](README.fr.md) | [Italiano](README.it.md) | **Español** | [Čeština](README.cs.md)

> **⚠️ Nota de actualización (desde v1.17.6):** La carpeta de la integración ahora se llama `ha_bosch_ebike` (antes `bosch_ebike`). Tu configuración, dispositivos y ajustes permanecen sin cambios. Si tras la actualización (por HACS o Marketplace) existen **ambas** carpetas en `config/custom_components/`, elimina una vez la antigua `bosch_ebike` y reinicia Home Assistant.

> ### ⚠️ Requisito regional
> Esta integración está pensada para una cuenta Bosch SingleKey ID **registrada dentro de la UE**. Utiliza la API oficial Bosch Data Act, que Bosch ofrece para cuentas de la UE. No hay garantía para otras regiones: el endpoint de la API puede rechazar las cuentas de allí, y entonces la integración no puede iniciar sesión. El informe de campo siguiente muestra que con una cuenta de EE. UU. puede funcionar.
>
> **Informe de campo EE. UU. (noviembre de 2026):** con una cuenta SingleKey ID registrada en EE. UU. (Smart System) la instalación funciona por completo: registrar la app en el portal Data Act, configurar la integración **y después activar el uso compartido de datos (paso 5)**. Sin el paso 5 el inicio de sesión funciona, pero Bosch devuelve **0 bicis y 0 recorridos sin mensaje de error**: completa primero el paso 5 y recarga la integración antes de suponer un bloqueo regional.
>
> Mientras falte el uso compartido de datos, Home Assistant muestra en **Ajustes → Sistema → Reparaciones** el aviso **«Bosch no indica ninguna bici para …»**. Desaparece en cuanto Bosch indica una bici.

> ### 🔌 Datos reales en vivo por Bluetooth (smart system v19+)
> Además de la integración, este repositorio contiene un **puente BLE para ESPHome** que convierte un ESP32 en una pasarela hacia el **Bosch eBike Live Data Interface**. Con él, el SoC de la batería, la velocidad, el cuentakilómetros y demás fluyen en tiempo real hacia Home Assistant. Desde hace poco existe además un **puente dual**: un único ESP32 se conecta así simultáneamente a dos eBikes Bosch.
>
> 🚀 **Flashear sin instalar ESPHome**: conecta un ESP32 (o ESP32-C3, p. ej. "C3 Mini") por USB, abre en Chrome / Edge **[https://xunil99.github.io/ha-bosch-ebike/](https://xunil99.github.io/ha-bosch-ebike/)** y pulsa *Install*. El instalador detecta el chip automáticamente y flashea el firmware adecuado (incluida la variante de puente dual). La configuración WiFi se realiza en el mismo paso del navegador. Guía completa (DE/EN) incl. emparejamiento mediante la app Flow: [`esphome/`](https://github.com/Xunil99/ha-bosch-ebike/tree/main/esphome).
>
> **Un enorme agradecimiento a PEPITO82** por sus incansables pruebas del puente dual: sin estas pruebas, el puente dual no funcionaría hoy en día, y yo lo habría abandonado hace tiempo.

> ### 🖥️ Opcional: pantalla de 4,3" para fecha, tiempo meteorológico y datos en vivo
> Además del puente, ahora hay un segundo firmware para el **Guition/Sunton JC4827W543** (ESP32-S3 con pantalla táctil IPS de 4,3"). Lee los sensores del puente desde Home Assistant y muestra la fecha, la hora, el tiempo meteorológico y hasta dos eBikes en paralelo. Los usuarios actuales del puente no tienen que cambiar nada; la pantalla es puramente aditiva. Guía de instalación: [`esphome/DISPLAY.md`](https://github.com/Xunil99/ha-bosch-ebike/blob/main/esphome/DISPLAY.md).

---

## Español

### Descripción

Esta integración personalizada conecta tu **Bosch eBike Smart System** con Home Assistant. Lee los datos de la bicicleta (kilometraje, horas de motor, ciclos de carga de la batería) y los datos de actividad (último trayecto, velocidad, cadencia, potencia) directamente desde la API oficial Bosch Data Act.

**Solo se admiten eBikes con Bosch Smart System** (no el sistema Classic Line).

### 🆕 eBike System 2 (BES2) – NUEVO, actualmente en pruebas (alpha)

La integración ahora **también** admite el más antiguo **eBike System 2 (BES2)**, además del Smart System. Los usuarios actuales del Smart System **no se ven afectados**: el sistema se elige **por cada entrada de integración**, tu configuración existente permanece sin cambios.

> **⚠️ Nota:** La compatibilidad con BES2 es **nueva y actualmente está en pruebas (alpha)**.

**Configuración (diferencia respecto al Smart System):** en el portal Bosch Data Act ([portal.bosch-ebike.com/data-act](https://portal.bosch-ebike.com/data-act)), los propietarios de BES2 inician sesión mediante **"Bosch eBike Connect user? Log in here"** (la identidad de eBike Connect), **no** con SingleKey ID, y crean una App / Client-ID como de costumbre. Para conceder el consentimiento de Data Act, el punto de entrada habitual en flow.bosch-ebike.com a menudo no funciona con cuentas eBike Connect - en su lugar necesitas este enlace directo, que te inicia sesión como usuario de eBike Connect y te lleva directamente a la página de Data Act: [flow.bosch-ebike.com/login?returnTo=%2Fdata-act&kc_idp_hint=ebike-connect](https://flow.bosch-ebike.com/login?returnTo=%2Fdata-act&kc_idp_hint=ebike-connect). Activa allí el **interruptor (toggle)** para el cliente creado anteriormente. Al añadir la integración en Home Assistant, elige **eBike System 2** en el **primer paso (selección de sistema)** y luego introduce el Client-ID.

**Conjunto de datos reducido frente al Smart System.** BES2 proporciona menos datos:

- **Disponible:** los trayectos (distancia, duración, velocidad media/máx., cadencia, potencia, desnivel, calorías, opcionalmente la frecuencia cardíaca a través del detalle de la actividad), las estadísticas totales y la traza GPS en el mapa.
- **No disponible:** cuentakilómetros, autonomía por modo de asistencia, próxima revisión, ciclos de carga de la batería / Wh durante su vida útil / State of Health, robo/ubicación y el puente BLE en vivo.

Estas entidades simplemente no existen para las bicis BES2.

### 🆕 COBI (SmartphoneHub, beta)

Desde la versión 1.20.0 la integración también lee **COBI**, es decir, el **SmartphoneHub con la app COBI.Bike**. Bosch ofrece para ello una interfaz propia en el portal Data Act, la "Activity & Hub API (COBI)". Smart System y eBike System 2 no cambian: el sistema se elige en cada entrada de la integración.

**Qué obtienes**

- Sensores del último recorrido: fecha, inicio, fin, distancia, duración, desnivel positivo, velocidad media, velocidad máxima y días desde el último recorrido
- Totales de todos los recorridos: número, distancia (sumada a partir de tus recorridos), duración, desnivel positivo y velocidad media
- Distancia y número de recorridos de esta semana (desde el lunes), este mes y este año
- Un dispositivo por cada SmartphoneHub con número de serie, rol (propietario o invitado) y fecha de activación
- El evento `ha_bosch_ebike_new_activity` en cada recorrido nuevo

**Qué falta porque Bosch no lo ofrece para COBI:** batería, cuentakilómetros de la bici, motor, ruta en el mapa, pulso, calorías, cadencia y potencia. Los mapas (2D, 3D, heatmap) quedan vacíos para COBI.

**Configuración**

1. Crea una app en el portal Bosch Data Act como se describe en el paso 1 (la misma redirect URI y login URL que en el Smart System). Allí inicias sesión con tu SingleKey ID. Si ya usas el Smart System, puedes usar la misma app y el mismo Client-ID.
2. Añade la integración en Home Assistant y elige **"COBI (SmartphoneHub, COBI.Bike app)"** en el primer paso.
3. Introduce el Client-ID e inicia sesión en Bosch.

Los datos se consultan cada 30 minutos. Solo cambian cuando la app COBI.Bike ha subido un recorrido. Para consultarlos al momento usa la acción `homeassistant.update_entity` sobre uno de los sensores.

Si Home Assistant muestra en **Ajustes → Sistema → Reparaciones** el aviso de que Bosch no ofrece datos de COBI, Bosch no ha devuelto ni un hub ni un recorrido. Normalmente aún no está activa la cesión de datos.

**Notas sobre la beta**

- El paso de configuración tiene una sección plegada **"Advanced (for testing only)"** con el campo **"Login route (kc_idp_hint)"**. Déjalo vacío. Solo sirve para probar otra vía de inicio de sesión si el inicio de sesión con SingleKey ID no funciona.
- El archivo de diagnóstico ayuda en las pruebas: **Ajustes → Dispositivos y servicios → Bosch eBike → ⋮ → Descargar diagnósticos**. Para COBI, la parte escrita por la integración solo contiene nombres de campos y recuentos: ninguna posición y ningún número de serie. Home Assistant añade datos generales como su versión y la zona horaria.
- Bosch no indica en qué unidad entrega el tiempo de pedaleo. La integración lo detecta sola. Si falta el tiempo de pedaleo, el sensor muestra el tiempo entre el inicio y el fin del recorrido (atributo `estimated`).
- Los recorridos sin motor (BIOBIKE) cuentan. El atributo `rides_by_bike_type` de los sensores de totales muestra el reparto.

### Funciones

- **Datos de la bicicleta:** kilometraje, horas de motor (totales y con asistencia), velocidad máxima de asistencia, modos de asistencia activos, velocidad del asistente de empuje, kilometraje del próximo mantenimiento
- **Datos de la batería:** Wh suministrados durante la vida útil, ciclos de carga (totales, en la bici, externos)
- **Último trayecto:** distancia, duración, velocidad media/máxima, cadencia (media/máx.), potencia del ciclista en vatios (media/máx.), calorías consumidas, desnivel (ascenso/descenso), título, fecha
- **Estadísticas totales:** número total de trayectos, distancia total, tiempo total de conducción, calorías totales, desnivel total, valores medios de velocidad/potencia/cadencia de todos los trayectos
- **Exportación de tracks GPS:** exportación de todos los trayectos como archivos GPX (con velocidad, cadencia y potencia como Garmin TrackPointExtension)
- **Vista de mapa interactiva:** tarjeta Lovelace personalizada con tracks GPS, codificación de colores según la velocidad, selector de fecha y navegación prev/next
- **Mapa 3D con chase-cam, control deslizante de tiempo y sombras de edificios:** tarjeta Lovelace personalizada (`bosch-ebike-3d-map-card`) para la vista de detalle del recorrido con edificios en 3D, una cámara que sigue a la bici desde atrás, velocidad de reproducción proporcional (por defecto 60× tiempo real) y sombras proyectadas según la posición del sol a la hora del recorrido (MapLibre + OpenFreeMap, gratuito y sin clave de API)
- **Tarjeta de dashboard con foto de la bici, datos en vivo y control de carga:** tarjeta Lovelace personalizada (`bosch-ebike-dashboard-card`) con foto propia de la bici, kilometraje, nivel de batería, estado de carga, sensor opcional de potencia de carga, control deslizante de SoC objetivo y botones de inicio/parada mediante un enchufe inteligente
- **Renovación automática del token** mediante refresh-token
- **Intervalo de sondeo de 10 minutos** (en el primer arranque se importan todos los trayectos)

### 🆕 Datos en vivo por Bluetooth (puente ESPHome)

Además de la integración en la nube, en la subcarpeta [`esphome/`](https://github.com/Xunil99/ha-bosch-ebike/tree/main/esphome) encontrarás un **componente externo de ESPHome** que convierte un ESP32 en una pasarela hacia el **Bosch eBike Live Data Interface (LDI)** (BLE, smart system v19+). Con él, los valores en tiempo real (velocidad, SoC de la batería, cadencia, potencia del ciclista, kilometraje, estado de las luces, estado del bloqueo, …) llegan a HA como sensores ESPHome, como complemento del historial de recorridos basado en la nube.

🚀 **El camino más rápido sin conocimientos de ESPHome**: conecta el ESP32, abre en Chrome / Edge **https://xunil99.github.io/ha-bosch-ebike/** y pulsa *Install*. El flasheo del firmware y la configuración WiFi se realizan completamente en el navegador; no es necesario instalar ESPHome.

Guía completa: **[esphome/README.md](https://github.com/Xunil99/ha-bosch-ebike/blob/main/esphome/README.md)**

> **Proyectos relacionados:** ¿No tienes un ESP32 a mano, pero sí una Raspberry Pi? [ha-bosch-ebike-pibridge](https://github.com/possm/ha-bosch-ebike-pibridge) de [@possm](https://github.com/possm) es una adaptación de la comunidad en Python (BlueZ + MQTT) que se ejecuta directamente en la Pi, admite **dos bicis a la vez** e incluye su propio dashboard web.

#### Usar valores en vivo para el cálculo exacto de los recorridos (opcional, desde v1.10.0)

Cuando el puente está en marcha, puedes configurar dos sensores en los **ajustes de la integración** (HA → *Ajustes → Dispositivos y servicios → Bosch eBike → Configurar*):

- **Sensor de kilometraje en vivo** (p. ej. `sensor.ebike_odometer_live`)
- **Sensor de nivel de batería en vivo** (p. ej. `sensor.ebike_battery_soc_live`)

Si están configurados, en cada actualización de recorrido la integración consulta al recorder de HA el valor de estos sensores al inicio y al final del recorrido. De las diferencias se obtiene:

- **Distancia exacta del recorrido** (diferencia de kilometraje en lugar del cálculo GPS de la nube).
- **Consumo exacto de batería en Wh** ((SoC inicial − SoC final) × capacidad de la batería / 100).

Estos valores sustituyen la estimación por instantánea anterior en los sensores *Last Ride Distance*, *Battery Consumption Wh*, *consumo %*, etc. Si al inicio o al final del recorrido no había ninguna muestra BLE disponible dentro de la ventana de tolerancia (±5 min) (bici fuera de alcance), la integración recurre de forma transparente a la antigua lógica de la nube. Ambos campos son opcionales e independientes: también puedes configurar solo uno de ellos.

### 🆕 Datos en vivo desde la app EBikeData

La app para iPhone [EBikeData](https://apps.apple.com/es/app/ebikedata/id6760475380) puede enviar los valores en vivo de tu bici Smart System a Home Assistant mientras está conectada a la bici por Bluetooth: nivel de batería, energía restante, temperatura de la batería, velocidad, modo de asistencia, potencia del ciclista y del motor, cadencia, cuentakilómetros, aporte propio y pendiente. Opcionalmente (se activa en la app) también la ubicación.

La parte de la app llega con EBikeData 2.2. Hasta que esa versión esté en el App Store, está disponible como beta en TestFlight: [unirse a la beta](https://testflight.apple.com/join/wn9vcGV3).

Cómo configurarlo:
1. Abre **Ajustes → Dispositivos y servicios → Bosch eBike → Configurar → Live data from EBikeData**.
2. Activa **Receive live data from EBikeData** y guarda.
3. Introduce la URL del webhook que aparece en EBikeData en **Cuenta → Home Assistant**: pégala, escanea el código QR de la notificación o toca en el iPhone el enlace «Open in EBikeData on the iPhone». Con Home Assistant Cloud hay además una URL de la nube que funciona también fuera de casa.

Los valores aparecen como sensores «Live …» en el dispositivo de la bici, junto con «Live status» (activo, conectado sin valores, desconectado), «Live last update» y, en cuanto llega una ubicación, el rastreador «Live location». Tras 10 minutos sin mensajes o al desconectarse, los valores pasan a «no disponible». La app envía como mucho cada 15 segundos, y en segundo plano solo mientras ya está funcionando por Bluetooth.

**Sensores de historial (opcional, experimental):** Sin cobertura en ruta, los valores en vivo de ese tiempo se pierden. El segundo interruptor **Keep history sensors for values sent later** del mismo menú crea además sensores «History …» por bici. Reciben cada valor en vivo con la hora de su medición, y la app entrega los valores perdidos en cuanto Home Assistant vuelve a estar accesible (hasta 7 días atrás, sin ubicación). En el gráfico la ruta queda entonces continua; solo quedan abiertos los primeros segundos de un corte. Estos sensores son solo para gráficos: las automatizaciones y los ayudantes reaccionarían a valores antiguos, para eso siguen los sensores «Live …». Duplican aproximadamente lo que los datos en vivo escriben en el recorder, y el historial llega tan atrás como conserve tu recorder (10 días por defecto). No hay estadísticas a largo plazo para ellos. La entrega posterior requiere EBikeData 2.8.2 o posterior; con versiones anteriores de la app los sensores muestran los mismos valores que los sensores Live.

La URL es la contraseña: quien la conozca puede enviar valores, así que no la compartas. Solo para Smart System, no para eBike System 2 ni COBI.

### Requisitos

1. Una eBike con **Bosch Smart System** (p. ej. Performance Line CX, SX, etc.)
2. Una cuenta **Bosch SingleKey ID** ([singlekey-id.com](https://singlekey-id.com))
3. Acceso al **portal Bosch eBike Flow** ([portal.bosch-ebike.com](https://portal.bosch-ebike.com))

---

### Guía paso a paso

#### Requisitos

1. Una cuenta **Bosch SingleKey ID**: si aún no tienes una, créala en [singlekey-id.com](https://singlekey-id.com)
2. Tu eBike debe estar vinculada a la **app Bosch eBike Flow** ([iOS](https://apps.apple.com/app/bosch-ebike-flow/id1504451498) / [Android](https://play.google.com/store/apps/details?id=com.bosch.ebike))

---

#### Paso 1: registrar la app en el portal Bosch Data Act

1. Ve a [portal.bosch-ebike.com/data-act/app](https://portal.bosch-ebike.com/data-act/app)
2. Inicia sesión con tu **SingleKey ID**
3. Haz clic en **"Crear app"**
4. Rellena el formulario:
   - **Nombre de la app:** p. ej. `Home Assistant`
   - **Confidential client:** dejar **DESACTIVADO**

   > **Cuidado, fácil de confundir:** los dos campos siguientes son direcciones `my.home-assistant.io` y se parecen a primera vista. **El orden en el formulario de Bosch puede diferir de esta tabla** - introduce cada valor en el campo con el **nombre correspondiente**, no por posición. Si los intercambias, obtendrás "Invalid parameters are given" al hacer clic en "Service aktivieren", o "Invalid parameter: redirect_uri" de Bosch al autorizar en Home Assistant.

   | Campo en el formulario de Bosch | Valor | Para qué sirve |
   |---|---|---|
   | **Redirect URI** | `https://my.home-assistant.io/redirect/oauth` | Dirección de retorno **después** del inicio de sesión en Bosch (callback OAuth) - debe ser exactamente esta, es la redirección oficial de "My Home Assistant" con la que Home Assistant completa el inicio de sesión automáticamente. |
   | **Login URL** | `https://my.home-assistant.io/redirect/config_flow_start/?domain=ha_bosch_ebike` | Enlace que abre **"Service aktivieren"** en el eBike Manager para **iniciar** el flujo de configuración directamente en tu instancia de Home Assistant. |

   > **Nota:** La integración "My Home Assistant" debe estar activada en HA (lo está por defecto). Si la has desactivado, introduce en **Redirect URI** `https://<tu-URL-de-HA>/auth/external/callback` en su lugar.

5. Tras crearla, recibirás un **Client-ID** (con el formato `euda-xxxxxxxx-...`).

#### Paso 2: guardar el Client-ID

Copia el **Client-ID**: lo necesitarás en seguida.

#### Paso 3: instalar la integración en Home Assistant

Instala la integración mediante el **Marketplace** (desde Home Assistant 2026.11, sustituye a HACS) o mediante **HACS** (hasta 2026.10), ver la sección más abajo, y reinicia Home Assistant. Solo entonces el enlace de autorización del eBike Manager podrá abrir el flujo de configuración.

#### Paso 4: configurar la integración (mediante "Service aktivieren")

1. Abre **Mi eBike → eBike Manager** y la sección **Data Act** (accesible mediante **[flow.bosch-ebike.com](https://flow.bosch-ebike.com)**).
2. En la entrada de la app que creaste en el paso 1, haz clic en **"Service aktivieren"**. A continuación se abre automáticamente tu instancia de Home Assistant (mediante la Login URL registrada en el paso 1).
3. En Home Assistant se abre el flujo de configuración: **pega el Client-ID**, **Autorizar**, inicia sesión en Bosch y confirma.
4. La integración ya está configurada - **pero las entidades aún faltan**. Es normal, continúa con el paso 5.

> **Nota:** Como alternativa, puedes añadir la integración manualmente (**Ajustes → Dispositivos y servicios → Añadir integración → "Bosch eBike"**, pega el Client-ID, Autorizar). Sin localhost y sin copiar y pegar: Home Assistant gestiona el retorno del inicio de sesión mediante la redirección de "My Home Assistant", y los tokens de acceso y de actualización se renuevan después automáticamente.

#### Paso 5: activar la compartición de datos por bicicleta

Sin la compartición activada, la API responde con **403 Forbidden** y no aparece ninguna entidad.

1. Vuelve a **Mi eBike → eBike Manager → Data Act**.
2. Activa allí el **interruptor (toggle)** para el cliente creado en el paso 1 - la compartición se aplica **por bicicleta**. Cuando la compartición está activa, la indicación cambia a **"Service deaktivieren"**.
3. En Home Assistant, recarga la integración **Bosch eBike** (**⋮ → Recargar**). Después aparecen todas las **entidades**.

> **eBike System 2 (BES2):** con una cuenta de eBike Connect, el camino por «Mi eBike → eBike Manager» a menudo no lleva a la página de Data Act. Usa en su lugar este enlace directo: [flow.bosch-ebike.com/login?returnTo=%2Fdata-act&kc_idp_hint=ebike-connect](https://flow.bosch-ebike.com/login?returnTo=%2Fdata-act&kc_idp_hint=ebike-connect). Activa allí el interruptor para el cliente del paso 1. Sin la compartición, Bosch normalmente no responde con 403 en BES2, sino con una lista de bicis vacía; Home Assistant muestra entonces en **Ajustes → Sistema → Reparaciones** el aviso **«Bosch no indica ninguna bici para …»**.

> **Varias apps registradas:** cada app (Client-ID) registrada en el portal Data Act tiene su propio interruptor. Si además de Home Assistant usas una segunda app con su propio Client-ID, activa la compartición para las dos. Si una app funciona y Home Assistant no, normalmente solo falta el interruptor del cliente de Home Assistant.

> Si todavía obtienes un 403 justo después de activarla o faltan entidades: espera unos minutos (la autorización se propaga en el servidor) y recarga de nuevo.

#### Paso 6: configurar la vista de mapa (opcional)

La integración incluye una tarjeta Lovelace interactiva para mostrar tus tracks GPS.

**Paso A: registrar el recurso**

> **Nota:** A partir de la versión 1.16.27, este recurso se registra **automáticamente** en cuanto Home Assistant ha arrancado por completo, de forma segura y sin modificar otros recursos existentes (la variante defectuosa y propensa a la pérdida de datos de versiones anteriores ha sido sustituida). **Por lo general, aquí no tienes que hacer nada.** Solo si la tarjeta aparece igualmente como "Custom element doesn't exist" (p. ej. porque gestionas los recursos en modo YAML), añádela una sola vez manualmente como sigue.

1. Ve a **Ajustes → Paneles de control**
2. Haz clic arriba a la derecha en el **menú de tres puntos ⋮** → **Recursos**
3. Haz clic en **+ Añadir recurso** (abajo a la derecha)
4. Introduce los siguientes datos:
   - **URL:** `/ha_bosch_ebike/bosch-ebike-map-card.js`
   - **Tipo de recurso:** módulo JavaScript
5. Haz clic en **Crear**

**Paso B: añadir la tarjeta al dashboard**

1. Abre el dashboard que quieras
2. Haz clic arriba a la derecha en el **lápiz ✏️** (modo de edición)
3. Haz clic en **+ Añadir tarjeta**
4. Desplázate hasta abajo del todo y elige **Manual** (entrada YAML)
5. Pega el siguiente código:
   ```yaml
   type: custom:bosch-ebike-map-card
   height: 400
   ```
6. Haz clic en **Guardar**

> **Consejo:** Puedes ajustar la altura (height) entre 200 y 1000 píxeles. Recomendación: 400 para smartphones, 500 para ordenadores.

**La tarjeta muestra:**
- Track GPS con codificación de colores según la velocidad (azul → verde → amarillo → rojo)
- Marcador de inicio (verde) y marcador de destino (rojo)
- Información del trayecto (distancia, duración, velocidad media/máx., desnivel, calorías)
- Botones **◀ Prev / Next ▶** y **selector de fecha** para hojear todos los trayectos
- El **botón ▶ de chase-cam** abre el recorrido visible en ese momento en una superposición a pantalla completa con la reproducción completa de la tarjeta 3D (2D / 3D / satélite, control deslizante, fijación al norte, pantalla completa). Se cierra con el botón X o con Escape.

> **Nota:** Si la tarjeta no se muestra correctamente tras una actualización, vacía la caché del navegador con `Ctrl+Shift+R` (hard reload).

> **Actualización de las tarjetas (HACS o Marketplace):** Las cuatro tarjetas Lovelace (Map, Heatmap, Calendar, Dashboard) están en un único archivo JS (`bosch-ebike-map-card.js`) y se actualizan automáticamente con la integración. Tras una actualización de versión por HACS o Marketplace, realiza un hard reload de la caché del navegador; de lo contrario, el selector de tarjetas puede no mostrar todavía una tarjeta nueva.

#### Instalación por Marketplace o HACS (alternativa)

**Manualmente en el Marketplace** (desde Home Assistant 2026.11, sustituye a HACS):

1. Abre **Configuración → Marketplace**. La primera vez debes aceptar la advertencia.
2. Haz clic arriba a la derecha en **Añadir desde enlace**
3. Escribe `https://github.com/Xunil99/ha-bosch-ebike` en **Enlace de GitHub** y haz clic en **Agregar**. Para ello hace falta una conexión con GitHub, el Marketplace la solicita.
4. Si no se detecta el **Tipo**, elige **Integración** y vuelve a hacer clic en **Agregar**
5. Abre el repositorio en el Marketplace, haz clic en **Instalar** y reinicia Home Assistant

Si ya habías instalado la integración con HACS: en el primer arranque con Home Assistant 2026.11, el Marketplace asume automáticamente tu contenido de HACS, incluidas las actualizaciones, y HACS se elimina.

**Manualmente con HACS** (Home Assistant hasta 2026.10):

1. Abre HACS en Home Assistant
2. Haz clic en **"Repositorios personalizados"** (tres puntos arriba a la derecha)
3. Añade la URL del repositorio: `https://github.com/Xunil99/ha-bosch-ebike`
4. Categoría: **Integración**
5. Instala la integración y reinicia Home Assistant

---

### Varias bicis o cuentas

La integración admite tanto varias cuentas como varias bicis por cuenta.

**Varias cuentas Bosch** (p. ej. una bici por miembro de la familia con su propio SingleKey ID):
1. Crea para cada cuenta un registro de app propio con su propio Client-ID en el portal Bosch Data Act
2. Añade la integración varias veces (**Ajustes → Dispositivos y servicios → + Añadir integración → Bosch eBike**) introduciendo cada vez el otro Client-ID
3. Cada instancia tiene sus propios sensores y recorridos

**Una bici, varias cuentas** (mediante «Compartir eBike» en la app Flow, p. ej. una bici familiar): Bosch indica la misma bici en cada cuenta, pero los recorridos pertenecen a la cuenta cuyo smartphone estaba conectado durante el recorrido. Configura cada cuenta como se describe en **Varias cuentas Bosch**. La instancia configurada primero conserva sus sensores y su historial sin cambios. Cada instancia adicional recibe para esta bici un dispositivo propio con el nombre de la instancia en el título (p. ej. «Cargo Line (Sam)») y sensores propios, de modo que los recorridos de ambas cuentas se ven uno junto al otro. Las instancias adicionales se llaman al principio «Bosch eBike 2», «Bosch eBike 3», etc.; cambia el nombre de la instancia en Home Assistant (**Ajustes → Dispositivos y servicios → Bosch eBike → ⋮ → Renombrar**) y su nombre aparece en el título del dispositivo.

**Varias bicis bajo una cuenta** (p. ej. dos bicis con el mismo SingleKey ID):
- La integración crea automáticamente sensores propios por bici (drive unit, batería, mantenimiento, etc.).
- Los recorridos se asignan a la bici cuyo `bikeId` entrega Bosch con el recorrido. Si falta o no pertenece a ninguna bici de la cuenta, interviene una heurística (comparación del valor `odometer` específico de la bici con `startOdometer + distance` del recorrido correspondiente).

**Integrar las bicis por separado** (Smart System, alternativa a la asignación automática): Bosch comparte los datos por bici y por app (paso 5 de la instalación). Si registras dos apps para la misma cuenta, cada una con su propio Client-ID, y en el eBike Manager compartes cada bici solo con una de las dos apps, Home Assistant tendrá dos instancias con una bici cada una. Cada recorrido pertenece entonces claramente a su bici y no queda nada por asignar. Procede como se describe en **Varias cuentas Bosch**, pero inicia sesión con la misma cuenta Bosch en las dos instancias. Consejo de [@JulianHock](https://github.com/JulianHock).

**Filtro en la tarjeta:** En cuanto hay más de una cuenta y/o más de una bici, la tarjeta Lovelace muestra automáticamente dos campos de selección encima de la lista:
- **Cuenta** (solo visible con varias cuentas)
- **Bici** (solo visible con varias bicis)

La selección filtra en vivo los recorridos mostrados; la ordenación funciona como de costumbre dentro del resultado filtrado.

Con **"Todas las bicis"** y más de una bici, el título del recorrido también se antepone con el nombre de esa bici (p. ej. "Trekking Rad — Bike Fahrt"), ya que Bosch a menudo solo entrega un título genérico, así que de lo contrario no se puede saber a qué bici pertenece un recorrido al recorrer el historial.

#### Fijar una tarjeta a una cuenta o bici

Si una tarjeta debe mostrar permanentemente exactamente una cuenta o una bici (p. ej. para tener dos tarjetas una junto a otra como vistas comparativas), añade `account_id` y/o `bike_id` en la configuración de la tarjeta. El desplegable correspondiente se oculta entonces y el filtro queda bloqueado.

Puedes elegir cómodamente los ID desde desplegables en el editor (arriba a la derecha en la edición de la tarjeta); no hace falta buscarlos manualmente. Opcionalmente, `title` puede sobrescribir la cabecera de la tarjeta:

```yaml
type: horizontal-stack
cards:
  - type: custom:bosch-ebike-map-card
    height: 400
    title: "Mi bici"
    account_id: <config_entry_id_cuenta_a>
  - type: custom:bosch-ebike-map-card
    height: 400
    title: "Bici de mi pareja"
    account_id: <config_entry_id_cuenta_b>
```

Ambas tarjetas muestran entonces siempre los recorridos de la cuenta bloqueada correspondiente y se puede navegar por el historial de recorridos de forma independiente con la selección de fecha/ordenación, ideal para comparar directamente, p. ej., dos recorridos realizados el mismo día. Las mismas opciones funcionan también en la `bosch-ebike-heatmap-card`.

### POI a lo largo de la ruta

En el mapa hay un interruptor 📍 en los controles. Al activarlo, se inicia en segundo plano una consulta a la API de Overpass que encuentra los siguientes puntos a lo largo de la ruta (máx. ~500 m del camino recorrido):

- 🔌 **Estaciones de carga** (`amenity=charging_station`)
- 🛠️ **Tiendas de bicicletas** y estaciones de reparación (`shop=bicycle`, `amenity=bicycle_repair_station`)
- 💧 **Agua potable** (`amenity=drinking_water`)
- 🚻 **Aseos** (`amenity=toilets`)
- 🍽️ **Gastronomía** (restaurantes, cafeterías, cervecerías al aire libre, comida rápida — `amenity=restaurant/cafe/biergarten/fast_food`)

Clic en un marcador → ventana emergente con el nombre, horario de apertura/dirección/sitio web (si están registrados en OSM) y un enlace a OpenStreetMap. Se muestran hasta 100 marcadores por recorrido; los resultados se almacenan en la localStorage del navegador.

### Recordatorios de mantenimiento

#### Establecer tú mismo la fecha de mantenimiento

Por cada bici hay dos entidades editables:

- **`date.<bike>_service_due_date`**: fecha en la que vence el próximo mantenimiento
- **`number.<bike>_service_due_odometer`**: kilometraje en el que vence el próximo mantenimiento

Mientras no introduzcas nada, ambas muestran el valor de la API de Bosch (si está registrado allí), y si no, nada. Los cambios en las entidades sobrescriben los valores de Bosch y se utilizan para los recordatorios de mantenimiento.

Para deshacerlo, cada bici tiene un botón **`button.<bike>_reset_service_due`** ("Reset Service Due"): descarta ambos valores manuales, tras lo cual vuelve a regir el valor de Bosch (o nada, si Bosch no proporciona ninguno). Para el kilometraje también basta con introducir `0`. El botón es necesario porque el selector de fecha de Home Assistant no admite un valor vacío.

#### Elementos de mantenimiento propios

Además del mantenimiento proporcionado por Bosch (`Next Service Date`/`Next Service Odometer`), puedes crear cualquier elemento de mantenimiento propio, p. ej. cambio de cadena cada 3000 km, inspección cada 365 días. Por cada bici se crea un sensor `Maintenance Items Due`; su valor es el número de elementos próximos a vencer o ya vencidos, y el atributo `items` enumera todos los detalles (kilómetros restantes, días restantes).

**Crear un elemento:** **Herramientas para desarrolladores → Servicios**, invoca el servicio `bosch_ebike.add_maintenance` con:
- `bike_id` (del atributo del sensor)
- `name` (p. ej. "Cambio de cadena")
- `interval_km` y/o `interval_days`

**Marcar un elemento como completado:** servicio `bosch_ebike.complete_maintenance` con `bike_id` e `item_id` (del atributo del sensor). Restablece la fecha y el kilometraje al momento actual.

**Eliminar un elemento:** servicio `bosch_ebike.remove_maintenance`.

**Eventos para automatizaciones:** Al alcanzar el umbral (por defecto: 30 días / 200 km antes del vencimiento) se lanzan eventos de HA:
- `ha_bosch_ebike_service_due_soon` / `ha_bosch_ebike_service_overdue` (para el mantenimiento de Bosch)
- `ha_bosch_ebike_maintenance_due_soon` / `ha_bosch_ebike_maintenance_overdue` (para los elementos propios)

Con ello puedes crear, p. ej., una notificación push o un recordatorio luminoso.

**Evento de recorrido nuevo (desde la v1.19.36):** la primera vez que un recorrido finalizado aparece en un sondeo se lanza `ha_bosch_ebike_new_activity`, exactamente una vez por recorrido. Los recorridos que ya existían al configurar la integración **no** lo lanzan, a propósito, para que una automatización nueva no se vea inundada por cientos de recorridos antiguos.

El payload es plano y viene ya en las unidades que usan los sensores, de modo que una plantilla no tiene que hacer ningún cálculo:

| Campo | Unidad | Contenido |
|---|---|---|
| `bike_id` | - | La bici a la que se atribuyó el recorrido (puede ser `null` en cuentas con varias bicis) |
| `activity_id`, `title`, `start_time` | - | Identificador, nombre y hora de inicio del recorrido |
| `distance_km` | km | Distancia |
| `duration_min` | min | Tiempo de conducción sin paradas |
| `average_speed`, `max_speed` | km/h | Velocidad media y máxima |
| `elevation_gain` | m | Desnivel acumulado de subida |
| `calories` | kcal | Calorías consumidas |
| `has_tricks` | - | `true` si Bosch proporciona datos de Trick Check para el recorrido |
| `tricks` | - | Los valores completos de Trick Check; si no, `null` |

Cualquier campo puede ser `null` si Bosch no lo proporciona para ese recorrido. Ten en cuenta que Bosch solo publica un recorrido una vez que la app lo ha subido, así que el evento llega cuando el recorrido llega a la nube, no en el momento en que dejas de pedalear.

### Estimación de autonomía

Por cada bici hay dos sensores que **estiman** la autonomía — a partir de
tu consumo real (media ponderada por distancia sobre los últimos ~500 km
de historial de recorridos):

- **`Estimated Range (Full Battery)`** — autonomía estimada con la batería
  llena (capacidad de la batería ÷ consumo medio en Wh/km). Solo a partir
  de datos de la nube, siempre disponible.
- **`Estimated Range (Current)`** — autonomía restante estimada
  (nivel actual de batería × capacidad ÷ consumo medio). Solo aparece si en
  las opciones de la integración está vinculado el **sensor de nivel de
  batería en vivo** del puente ESPHome; se actualiza al instante con los
  cambios de SoC.

> ⚠️ **Es una estimación, no una garantía.** La autonomía real depende mucho
> del modo de asistencia, la topografía, el viento, la temperatura y el
> estado de la batería. La base de cálculo puede consultarse en los
> atributos del sensor (`wh_per_km`, `tours_used`, `window_km`). Mientras
> haya menos de 3 recorridos o 30 km de datos de consumo, los sensores
> permanecen vacíos.

Los recorridos cuya energía registrada es irrealmente baja (menos de 2,5 Wh/km, o 0 Wh, normalmente porque solo se captó en parte) se ignoran en la estimación, porque harían que la autonomía pareciera demasiado alta. Los atributos `tours_ignored` y `tours_ignored_sample` indican cuántos y cuáles son, cada uno con la fuente de su energía (`cloud` = el contador de energía de la nube de Bosch, `ble_live` = el nivel de batería en vivo del puente); `tours_used_by_source` cuenta los recorridos utilizados por fuente, `wh_per_km_min` y `wh_per_km_max` muestran su rango. Tampoco se usan los recorridos de menos de 5 km: un recorrido corto dice poco sobre la autonomía de uno largo y es el más difícil de medir con precisión. `tours_too_short` los cuenta. Si casi todos los recorridos quedan excluidos, los sensores permanecen vacíos hasta que haya suficientes recorridos utilizables. La autonomía oficial de Bosch por modo, y como un único valor (el sensor `Range Band`, por ejemplo «37–80 km»), no se ve afectada.

### Resumen del proceso de carga

La nube de Bosch no conoce siquiera el concepto de "cargar": solo informa del nivel de batería en el momento de la última sincronización. Sin embargo, quien utiliza el [puente LDI de ESPHome](https://github.com/Xunil99/ha-bosch-ebike/tree/main/esphome) dispone de un **nivel de batería en vivo**, y con eso se puede reconstruir el proceso de carga completo.

Si en las opciones hay un sensor de SoC en vivo vinculado a una bici, para ella se crea el sensor **`Last Charge Energy`** (Wh). Su valor es la energía suministrada en el último proceso de carga completado, calculada a partir del aumento del nivel de batería y de la capacidad de batería configurada. Como atributos están disponibles:

| Atributo | Contenido |
|---|---|
| `start_soc`, `end_soc`, `soc_delta` | Nivel de batería al principio y al final, así como la diferencia (%) |
| `energy_wh` | Energía suministrada en Wh (`null` si no se conoce ninguna capacidad) |
| `duration_min` | Duración del proceso de carga en minutos |
| `started_at`, `ended_at` | Inicio y fin como marcas de tiempo ISO 8601 |
| `signal_gaps` | Cuántas veces falló el sensor en vivo durante la carga |
| `in_progress` | `true` mientras se está cargando |

**Por qué esto resiste los cortes de conexión:** un puente BLE pierde la bici de vez en cuando; ese es el caso normal, no la excepción (véase el issue #68). Por eso, un corte **nunca** da por terminado un proceso de carga; solo se contabiliza en `signal_gaps`. De lo contrario, cada breve salida del alcance de radio se notificaría como una carga completada del 20 %.

Un proceso de carga se considera terminado cuando el nivel de batería baja al menos un 1 % (se vuelve a rodar con la bici) o deja de subir durante 30 minutos (cargador terminado o desenchufado). Siempre se notifica el **valor máximo**, no la última medición: una batería que alcanza el 100 % y después cae al 99 % por autodescarga se cargó al 100 %. Las cargas por debajo del 3 % ni siquiera se publican, para que una recarga breve en el pasillo no sobrescriba la carga real de la noche anterior.

El sensor sobrevive a un reinicio de Home Assistant: la última carga completada se restaura. Un proceso de carga *en curso* en el momento del reinicio no se reconstruye, a propósito. Funciona también con eBike System 2, ya que solo se evalúa la señal en vivo.

#### En el panel de energía

Además se crea el sensor **`Total Charged Energy`**, un contador que solo aumenta y que abarca todos los procesos de carga completados. Puedes añadirlo en **Ajustes → Paneles de control → Energía → Dispositivos individuales**; después el eBike aparece con sus propios costes junto al consumo doméstico.

> ⚠️ **Esta es la energía que entra en la batería, no la que se toma del enchufe de la pared.** Se calcula a partir del aumento del nivel de batería y de la capacidad de batería configurada. Un cargador pierde aproximadamente entre un 10 y un 15 %, así que la electricidad realmente facturada es mayor. Si tienes un enchufe inteligente con medición en el cargador, registra **ese** en el panel de energía en lugar de este sensor, porque mide exactamente lo que se factura.

Por cierto, el sensor ya existente `Wh Lifetime` no sirve para esto, aunque Home Assistant lo ofrezca: cuenta la energía **suministrada** por la batería, es decir, la de rodar, no la de cargar.

### Tarjeta planificador de rutas (BRouter)

La tarjeta `bosch-ebike-routeplanner-card` planifica rutas en bici
directamente en el dashboard — sobre la base del router de código abierto
[BRouter](https://brouter.de):

```yaml
type: custom:bosch-ebike-routeplanner-card
height: 480
```

- **Puntos de ruta con un clic** en el mapa (salida, destino, tantos puntos
  intermedios como quieras; arrastrar un marcador = mover, hacer clic en él
  = eliminar)
- **Perfiles:** Trekking, Bicicleta de carretera, MTB, La más corta
- **POI a lo largo de la ruta** (botón 📍): estaciones de carga, tiendas de
  bicicletas/talleres, agua potable, baños y **gastronomía** (restaurantes,
  cafeterías, cervecerías al aire libre) — datos de OpenStreetMap/Overpass
- **Resultado:** distancia, ascenso/descenso, tiempo de marcha, **consumo
  estimado** (tu consumo medio de la estimación de autonomía × distancia)
- **Comprobación de batería:** indicador tipo semáforo que muestra si la
  ruta es viable con el nivel de batería actual (requiere el sensor de nivel
  de batería en vivo vinculado) — como los sensores de autonomía, una
  **estimación**, no una garantía
- **Perfil de elevación** como diagrama debajo del mapa
- **Exportación GPX** de la ruta planificada (importable en Garmin Connect,
  Komoot, la app Flow y otros)
- **Guardar y cargar rutas:** guarda las rutas planificadas con el nombre
  que quieras (almacenadas en Home Assistant, disponibles en todos tus
  dispositivos), recárgalas desde la lista 📁, sigue editándolas o elimínalas

Opciones: `title`, `height`, `brouter_url` (instancia BRouter propia en
lugar de brouter.de), `entity` (sensor de autonomía), `soc_entity` (nivel
de batería en vivo).

> **Privacidad:** Las coordenadas de los puntos de ruta se envían al servidor
> BRouter configurado para calcular la ruta — por defecto el servidor público
> `brouter.de`, financiado con donaciones. Si prefieres evitarlo, ejecuta
> BRouter por tu cuenta (Docker) e introduce la URL en `brouter_url`.

### Tarjeta heatmap: todos los recorridos en un solo mapa

Una segunda variante de tarjeta, `bosch-ebike-heatmap-card`, superpone todos los recorridos de una selección como líneas semitransparentes. Desplegables de filtro para el periodo (30 días / 3 meses / 12 meses / todo), cuenta y bici. Debajo, una línea de estado con el número de recorridos y kilómetros de la selección. El estilo del mapa y el aspecto del trazado son configurables, por defecto un azul intenso que resalta bien sobre las carreteras rojas/naranjas del mapa base de OSM.

```yaml
type: custom:bosch-ebike-heatmap-card
height: 600
map_style: topo        # osm (por defecto) / topo / sat
track_color: "#0050ff" # valor por defecto, aquí solo a modo de ejemplo
track_opacity: 0.5     # 0-1
track_weight: 3        # grosor de línea en px
```

Las cuatro opciones son opcionales; sin especificarlas se aplican los valores por defecto indicados arriba.

La primera visualización puede tardar un poco: por cada recorrido aún no recuperado se hace una llamada adicional a la API (con límite de concurrencia). Los tracks se almacenan en memoria en el lado del servidor; las llamadas posteriores son inmediatas.

### Tarjeta de calendario: heatmap estilo GitHub de los días de pedaleo

La tarjeta `bosch-ebike-calendar-card` muestra un heatmap anual al estilo del resumen de contribuciones de GitHub: 7 filas para los días de la semana, una columna por semana natural, cada celda coloreada según los kilómetros recorridos ese día. Al pasar el ratón aparece un tooltip con la fecha, el número de recorridos y la distancia. La línea de estadísticas inferior muestra los días activos, los recorridos y la distancia total del periodo elegido.

```yaml
type: custom:bosch-ebike-calendar-card
```

Desplegables de filtro arriba para el periodo (12 meses / 24 meses / 5 años / todo), cuenta y bici. Se puede bloquear a un filtro fijo de cuenta o bici mediante YAML (las mismas opciones que en las tarjetas de mapa y heatmap):

```yaml
type: custom:bosch-ebike-calendar-card
title: Año ciclista de Volker
account_id: 01HXYZ...
bike_id: bike-uuid-1
```

Categorías de color por día: vacío, 1-10 km, 10-25 km, 25-50 km, 50+ km. Los colores provienen de las variables del tema de HA; los temas claros se ven como GitHub-Light, y en modo oscuro se carga automáticamente la paleta oscura correspondiente.

> **Proyectos relacionados:** ¿Quieres más estadísticas? [ebike-cards](https://github.com/JulianHock/ebike-cards) de [@JulianHock](https://github.com/JulianHock) completa estas tarjetas con estadísticas de salidas por semana, mes o año (también tiempo de conducción y calorías), la comparación de varias bicis, trucos por bici, la última salida, récords y un objetivo anual. Las tarjetas solo necesitan esta integración, se instalan a través de Marketplace o HACS como repositorio personalizado (categoría Dashboard) y por ahora están etiquetadas en alemán. [Abrir en Marketplace o HACS](https://my.home-assistant.io/redirect/hacs_repository/?owner=JulianHock&repository=ebike-cards&category=plugin)

### Mapa 3D: seguimiento con chase-cam, control deslizante de tiempo y posición del sol

La tarjeta `bosch-ebike-3d-map-card` es un mapa paralelo al mapa 2D clásico. Comienza con una lista de los últimos recorridos. Al hacer clic en un recorrido se abre la vista de detalle 3D con MapLibre y tiles vectoriales gratuitas de OpenFreeMap: la **cámara sigue a la bici en perspectiva de tercera persona** ("chase-cam"), el bearing gira acorde con la dirección de marcha, y el pitch y el zoom son configurables. Al mover el control deslizante, la cámara gira a la vez. La iluminación del mapa se adapta a la posición del sol a la hora del recorrido.

```yaml
type: custom:bosch-ebike-3d-map-card
title: Tour in 3D
height: 540
default_pitch: 55      # inclinación de la chase-cam
chase_zoom: 17         # aprox. 100 m de visión hacia delante
playback_speed: 60     # 60x tiempo real (recorrido de 1 h = 1 min de reproducción)
```

**Qué muestra la tarjeta:**

- Lista de recorridos (vista por defecto) con fecha, título, distancia y duración
- Chase-cam 3D tras hacer clic en un recorrido, con extrusiones de edificios de OpenStreetMap
- Polilínea del track en dos capas (resplandor + línea principal) para una buena legibilidad
- Marcadores de inicio y destino, además de un marcador de posición azul pulsante que representa la bici
- Control deslizante de tiempo con las horas de inicio/fin del recorrido, desplazable; la cámara gira de forma síncrona
- Botón de reproducción/pausa para la reproducción a cámara rápida (duración configurable)
- Estadísticas en vivo según la posición del control deslizante: distancia acumulada, velocidad, altitud
- El chip de hora y sol en la superposición muestra la hora actual y la fase de luz diurna (noche, crepúsculo, hora dorada, luz diurna)
- **Sombras proyectadas de los edificios** sobre el suelo, proyectadas a partir del acimut y la altura del sol a la hora del control deslizante. Las sombras se muestran con luz diurna, se alargan cuando el sol está bajo (limitadas a 400 m) y se ocultan de noche. Se actualizan automáticamente cuando la cámara gira hacia una nueva zona urbana o se mueve el control deslizante.
- **Exportación de vídeo** a la derecha del control deslizante: el botón de grabación inicia una reproducción desde el principio del recorrido y graba en paralelo el contenido del mapa como vídeo. Al final del recorrido se descarga automáticamente el archivo (aprox. 20-40 MB por minuto). El formato lo determina el navegador: **MP4** en Chrome moderno (≥ 126) y Safari (≥ 14.4), de lo contrario **WebM**. Completamente en el navegador mediante `canvas.captureStream()` + `MediaRecorder`; el servidor de HA no interviene en absoluto.
- El botón de retorno vuelve a la lista de recorridos

**Opciones de configuración de la tarjeta:**

| Opción | Por defecto | Descripción |
|---|---|---|
| `title` | "Bosch eBike 3D-Touren" | Texto de la cabecera |
| `height` | 540 | Altura de la tarjeta en píxeles |
| `default_pitch` | 55 | Inclinación de la chase-cam (20-65°). 20 ≈ vista de pájaro, 65 ≈ primera persona |
| `chase_zoom` | 17 | Zoom de la chase-cam (14-19). Más alto = más cerca, 17 ≈ 100 m de visión hacia delante |
| `chase_lookahead` | 30 | Distancia de anticipación en metros. A qué distancia por delante de la bici se sitúa el objetivo de la cámara. Más pequeño = bici más arriba en la imagen. 0 = cámara centrada directamente en la bici. |
| `smooth_window` | 15 | Ventana de suavizado del bearing. Más alto = cámara más suave, pero recorta más las curvas. 5 se siente tembloroso, 40 resulta muy lento |
| `track_smooth_window` | 2 | Suavizado de la posición del track para la trayectoria de la cámara. 0 = desactivado (GPS en bruto, puede temblar), 2 = suave (por defecto), 5+ puede recortar visiblemente las curvas. La línea del track mostrada siempre refleja el GPS en bruto, independientemente de este valor |
| `playback_speed` | 60 | Multiplicador de tiempo real con el botón de reproducción. 60 = 60× más rápido que el trayecto real; un recorrido de 1 h se reproduce en 1 min, uno de 30 min en 30 s |
| `animate_seconds` | — | Opcional. Fuerza una duración de reproducción fija (p. ej. siempre 25 s), sobrescribe `playback_speed` |
| `show_date` | 1 | Mostrar el chip de fecha en la superposición (0 = desactivado) |
| `show_time` | 1 | Mostrar el chip de hora en la superposición (0 = desactivado) |
| `show_sun` | 1 | Mostrar el chip de posición del sol en la superposición (0 = desactivado) |
| `show_speed` | 1 | Mostrar la velocidad en la barra de estadísticas inferior (0 = desactivado) |
| `show_distance` | 1 | Mostrar la distancia acumulada en la barra de estadísticas (0 = desactivado) |
| `show_elevation` | 1 | Mostrar la altitud (0 = desactivado) |
| `stats_as_chips` | 0 | 1 = distancia, velocidad y altitud como chips de superposición arriba a la izquierda en lugar de abajo en la barra de estadísticas. 0 = línea de estadísticas clásica en la barra de control (por defecto) |
| `account_id` | (vacío) | Fijar a una cuenta, como en el mapa 2D |
| `bike_id` | (vacío) | Fijar a una bici |

Nota: los elementos de superposición ocultos faltan automáticamente también en el vídeo descargado, ya que la grabación simplemente captura el contenido del mapa mostrado.

**Dependencias y notas:**

- MapLibre GL se descarga desde unpkg.com en la primera apertura (aprox. 800 KB comprimido con gzip, luego se almacena en caché)
- OpenFreeMap proporciona las tiles vectoriales sin clave de API y sin registro
- El mapa solo se carga cuando el usuario lo abre realmente. Las tarjetas existentes (Map, Heatmap, Calendar, Dashboard) no se ven afectadas.
- El renderizado 3D es fluido en ordenadores y dispositivos móviles modernos. Con tracks muy largos (> 10.000 puntos) puede haber tirones en dispositivos antiguos.
- La cobertura de edificios de OSM es densa en las ciudades y más escasa en el campo. Los recorridos por zonas urbanas son los que más se benefician.
- Las **sombras del terreno** (montañas, colinas) no están incluidas deliberadamente. Requerirían una fuente de tiles DEM (Maptiler con clave de API, AWS-Open-Data-SRTM o datos de altitud alojados por uno mismo) más un ray-casting propio en el shader. Si hay interés, esto podría añadirse en una versión posterior.

### Tarjeta de dashboard: foto de la bici, datos en vivo y control de carga

La tarjeta `bosch-ebike-dashboard-card` está pensada como visualización combinada para el dashboard del salón: arriba, una foto propia de la bici; debajo, los valores en vivo del puente ESPHome y, opcionalmente, los elementos de control de un enchufe inteligente al que está conectado el cargador. Todos los campos son opcionales: lo que no esté configurado, la tarjeta lo oculta limpiamente en lugar de renderizar una línea vacía.

```yaml
type: custom:bosch-ebike-dashboard-card
title: Performance CX
bike_image: /local/ebike-cx.jpg
odometer_entity: sensor.ebike_odometer_live
battery_entity: sensor.ebike_battery_soc_live
charging_entity: binary_sensor.ebike_charger_connected
last_tour_distance_entity: sensor.bosch_ebike_last_activity_distance
charge_power_entity: sensor.ebike_smart_plug_power
range_entity: sensor.cx_estimated_range_current
charge_switch_entity: switch.ebike_smart_plug
target_soc_entity: input_number.ebike_target_soc
```

**Qué muestra la tarjeta:**

- **Foto de la bici** con carga integrada en el editor de la tarjeta (eliges la imagen y la tarjeta escribe la ruta por sí misma). Como alternativa, la referencia clásica mediante `/config/www/` y `/local/archivo.jpg`. Marcador de posición con icono de bicicleta mientras no haya nada configurado.
- **Casilla de kilometraje** y, opcionalmente, **distancia del último recorrido** y **potencia de carga en vatios**
- **Autonomía restante estimada** como casilla (`≈ 62 km`) — automática en cuanto existe el sensor "Autonomía estimada (actual)", o explícitamente mediante `range_entity`. Igual que los sensores, es una **estimación**.
- **Pills de estado** para el estado de carga y el porcentaje de batería
- **Control deslizante de SoC objetivo** que establece el valor de un `input_number`
- **Botones de inicio y parada** con confirmación de doble clic al parar (protección contra errores)
- **Barra de batería** abajo, que cambia a naranja por debajo del 35 % y a rojo por debajo del 15 %
- **Lista de mantenimiento** con tantos elementos libremente definibles como quieras (engrasar la cadena, mantenimiento, revisar los frenos, …); en el editor se eligen entre 11 sugerencias o como texto libre. Por cada elemento, un disparador por intervalo de km o por intervalo de días. Aparecen automáticamente en el dashboard en cuanto vencen en los próximos **500 km** o **30 días**: los elementos vencidos en rojo, los próximos a vencer en amarillo, ordenados por urgencia. Con un botón verde de marca de verificación por línea puedes marcar un elemento directamente como "completado". **Almacenamiento en Home Assistant** (`/config/.storage/`, separado por bici) en lugar de en la caché del navegador: los elementos sobreviven a los cambios de navegador, están sincronizados en todos los dispositivos y también pueden gestionarse desde automatizaciones mediante los servicios de HA `bosch_ebike.add_maintenance`, `bosch_ebike.update_maintenance`, `bosch_ebike.complete_maintenance` y `bosch_ebike.remove_maintenance`. En el editor de la tarjeta eliges la bici de un desplegable; los mantenimientos correspondientes aparecen justo debajo y se guardan en vivo en el backend.
- **Comparativa de CO₂ y costes de combustible** frente al coche: dos casillas, "total" y "último recorrido", con los kg de CO₂ y los € ahorrados. En el editor eliges el vehículo de comparación entre 7 presets realistas (utilitario/clase media/SUV, cada uno en gasolina o diésel, más coche eléctrico con energía verde); opcionalmente puedes sobrescribir el precio del combustible/electricidad por litro/kWh.

**Requisitos para la funcionalidad completa:**

- Un **puente ESPHome Bosch eBike** en funcionamiento para el nivel de batería, el kilometraje y la detección de carga
- Un **enchufe inteligente** (Shelly, Tasmota, Fritz!DECT, etc.) que aparezca en HA como `switch.*` y, opcionalmente, como sensor de potencia `sensor.*_power`, si quieres ver el inicio/parada y la potencia de carga
- Un `input_number.*` con rango 0-100, si quieres usar el control deslizante de SoC objetivo

La **parada automática al alcanzar el SoC objetivo** no está implementada deliberadamente en la propia tarjeta, sino como automatización de HA, para que puedas configurar libremente tolerancias, condiciones horarias o lógica de varios dispositivos. Automatización de ejemplo:

```yaml
alias: eBike parada automática al SoC objetivo
trigger:
  - platform: numeric_state
    entity_id: sensor.ebike_battery_soc_live
    above: input_number.ebike_target_soc
action:
  - service: switch.turn_off
    target:
      entity_id: switch.ebike_smart_plug
mode: single
```

### Artículos de Wikipedia a lo largo de la ruta

En la tarjeta Lovelace hay un interruptor 📚 en los controles del mapa. Si está activado, la tarjeta busca cada 2 km a lo largo de la ruta recorrida artículos de Wikipedia cercanos y los muestra como marcadores (i). Un clic abre una pequeña ventana emergente con el título, una imagen de vista previa, una breve descripción y un enlace al artículo completo.

- El **idioma** se rige por la configuración de idioma de HA; si no hay resultados, se recurre al inglés
- **Máximo 30 marcadores** por recorrido; las zonas densas se agrupan
- El **estado del interruptor y los resultados** se almacenan en caché en el navegador (`localStorage`); al cambiar de recorrido se obtienen datos nuevos
- **Nota de privacidad**: al activar la capa se envían coordenadas de puntos de apoyo de la ruta a la API de Wikipedia; la capa está desactivada por defecto

### Solución de problemas

| Problema | Solución |
|----------|----------|
| Sin entidades tras la configuración | Activar el interruptor de compartición de datos en el eBike Manager (paso 5) |
| BES2: se notifica éxito, pero 0 bicis | Activar la compartición de datos mediante el enlace de eBike Connect indicado arriba |
| "Cliente no encontrado" al iniciar sesión | Usar "Service aktivieren" en el eBike Manager (paso 4) y comprobar errores tipográficos/espacios en el Client-ID |
| "Error de configuración, se volverá a intentar" tras un reinicio, o el Client-ID ya no existe en Bosch | Desde v1.19.64 Home Assistant pide volver a iniciar sesión (Ajustes → Dispositivos y servicios → Bosch eBike). Allí se puede cambiar el Client-ID: si la app ya no existe en el portal, registra primero una nueva app (paso 1) e introduce su Client-ID. Las entidades y los ajustes se conservan |
| "Invalid state" / falla el retorno | ¿Está "My Home Assistant" activado en HA? La Redirect URI en el portal debe ser `https://my.home-assistant.io/redirect/oauth` |
| "Invalid parameters are given" al hacer clic en "Service aktivieren", o "Invalid parameter: redirect_uri" de Bosch al autorizar | ¿Has intercambiado Redirect URI y Login URL en el portal de Bosch? Revisa el paso 1 - ambas son direcciones `my.home-assistant.io` y se parecen; cada valor debe ir en el campo con el nombre correspondiente |
| Kilometraje irrealmente alto | El odómetro se entrega en metros y se convierte automáticamente a km |
| Faltan los datos de actividad | Comprueba si la compartición de actividades está activa en el portal Flow |
| Token no aceptado | Comprueba si el Client-ID se ha introducido correctamente |

---

### Sensores disponibles

#### Sensores de la bici
| Sensor | Unidad | Descripción |
|--------|--------|-------------|
| Odometer | km | Kilometraje total |
| Motor Total Hours | h | Tiempo total de funcionamiento del motor |
| Motor Assist Hours | h | Tiempo de funcionamiento del motor con asistencia |
| Max Assist Speed | km/h | Velocidad máxima de asistencia |
| Active Assist Modes | - | Lista de los modos de asistencia activos |
| Walk Assist Speed | km/h | Velocidad del asistente de empuje |
| Next Service Odometer | km | Kilometraje del próximo mantenimiento |
| Estimated Range (Full Battery) | km | Autonomía estimada con batería llena (a partir del consumo medio, ¡estimación!) |
| Estimated Range (Current) | km | Autonomía restante estimada (SoC en vivo necesario, ¡estimación!) |
| Last Charge Energy | Wh | Energía del último proceso de carga (SoC en vivo necesario) |
| Total Charged Energy | Wh | Suma de todas las cargas, para el panel de energía (SoC en vivo necesario) |

#### Sensores de batería (por batería)
| Sensor | Unidad | Descripción |
|--------|--------|-------------|
| Wh Lifetime | Wh | Vatios-hora suministrados durante la vida útil |
| Charge Cycles | - | Ciclos de carga totales |
| Cycles On Bike | - | Ciclos de carga en la bici |
| Cycles Off Bike | - | Ciclos de carga externos |

#### Sensores de actividad (último trayecto)
| Sensor | Unidad | Descripción |
|--------|--------|-------------|
| Last Ride Title | - | Nombre del trayecto |
| Last Ride Date | - | Fecha/hora |
| Last Ride Distance | km | Distancia |
| Last Ride Duration | min | Duración del trayecto (sin paradas) |
| Last Ride Avg/Max Speed | km/h | Velocidad media/máxima |
| Last Ride Avg/Max Cadence | rpm | Cadencia |
| Last Ride Avg/Max Rider Power | W | Potencia del ciclista |
| Last Ride Calories | kcal | Calorías consumidas |
| Last Ride Elevation Gain/Loss | m | Desnivel (ascenso/descenso) |

#### Estadísticas totales (de todos los trayectos)
| Sensor | Unidad | Descripción |
|--------|--------|-------------|
| Total Rides | - | Número total de trayectos |
| Total Distance (Activities) | km | Distancia total de todos los trayectos |
| Total Ride Duration | h | Tiempo total de conducción |
| Total Calories | kcal | Consumo total de calorías |
| Total Elevation Gain | m | Desnivel total |
| Avg Speed (All Rides) | km/h | Velocidad media de todos los trayectos |
| Avg Rider Power (All Rides) | W | Potencia media del ciclista |
| Avg Cadence (All Rides) | rpm | Cadencia media |

#### Botones
| Botón | Descripción |
|-------|-------------|
| Import All GPS Data | Exporta los tracks GPS de todos los trayectos como archivos GPX |
| Import Latest GPS Data | Exporta el track GPS del último trayecto como GPX |

> **Ubicación de almacenamiento:** Los archivos GPX exportados se guardan localmente en el directorio de configuración de Home Assistant, en:
> ```
> /config/bosch_ebike_gps/
> ```

#### 🆕 Entidades Data Act ampliadas (desde la v1.18.0)

Estas entidades provienen de categorías adicionales de Bosch Data Act (servicio de autonomía, libro de servicio digital, Bike Pass, diagnóstico). **Requieren su propia compartición de datos independiente en el portal Flow** (consulta la nota más abajo).

| Entidad | Tipo/unidad | Descripción |
|---------|-------------|-------------|
| Reachable Range {Eco/Tour/eMTB/Turbo} | sensor / km | Estimación oficial de Bosch de la autonomía por modo de asistencia (un sensor por modo activo) |
| Range Band | sensor / texto | Las mismas cifras de Bosch como un único valor, del modo de asistencia más bajo al más alto (por ejemplo «37–80 km»), como en la app Flow |
| Next Service Date | sensor / fecha | Próxima revisión como fecha (complementa el Next Service Odometer en km) |
| State of Health | sensor / % | Estado de salud de la batería por batería, del libro de servicio digital |
| Measured Capacity | sensor / Wh | Capacidad de batería medida por el distribuidor, por batería |
| Theft Reported | binary_sensor | Si se ha notificado un robo para la bici (del Bike Pass) |
| Last Known Location | device_tracker | Última ubicación conocida en caso de robo notificado (del Bike Pass) |
| Software Update Available | binary_sensor | Si hay una actualización de software disponible para la bici |
| Lifetime Distance {modo} | sensor / km | Distancia de por vida por modo de asistencia (del libro de servicio) |
| Lifetime Energy {modo} | sensor / Wh | Energía de por vida por modo de asistencia (del libro de servicio) |
| Last Service Date | sensor / fecha | Fecha de la última revisión |
| Last Service Dealer | sensor | Distribuidor de la última revisión |
| Last Service Odometer | sensor / km | Kilometraje en la última revisión |
| Components | sensor (diagnóstico) | Componentes instalados según el diagnóstico |
| Last Ride Start Odometer | sensor / km | Kilometraje de inicio del último trayecto |
| Last Ride Max Altitude | sensor / m | Altitud máxima del último trayecto |

> **⚠️ Nota importante sobre estas entidades:** Estas categorías de datos adicionales requieren su **propia compartición de datos Data Act independiente en el portal Flow**: no están cubiertas automáticamente por el consentimiento básico. Además:
> - La **ubicación en caso de robo** (`Last Known Location`) **solo se rellena cuando se ha notificado un robo**: no hay **seguimiento de ubicación continuo**.
> - El **estado de salud de la batería (State of Health)** y la capacidad medida **solo están disponibles tras una medición de capacidad en el distribuidor**.
> - Los datos del **libro de servicio y de los informes de cliente** (Last Service, valores de por vida) solo aparecen si existen tales registros.
>
> De lo contrario, estas entidades muestran «desconocido»: es **intencionado** (by design).

---

### Licencia

Licencia MIT: consulta [LICENSE](LICENSE) para más detalles.

### Créditos

Creado por [Volker Hauffe](https://github.com/Xunil99).

**Julian ([@JulianHock](https://github.com/JulianHock)) creó las tarjetas complementarias [ebike-cards](https://github.com/JulianHock/ebike-cards) y corrigió las duraciones del Trick Check ([PR #93](https://github.com/Xunil99/ha-bosch-ebike/pull/93)).** ¡Gracias!

Esta integración utiliza la [Bosch eBike Data Act API](https://portal.bosch-ebike.com/data-act) oficial.
