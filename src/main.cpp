/**
 * @file  main.cpp
 * @brief Archivo principal del sistema de despacho de combustible.
 * 
 * Este archivo contiene la lógica principal para la gestión de hardware, tareas, 
 * comunicación, eventos y control de periféricos en el sistema.
 */

#include "main.h"
#include "github_ca.h"
#include <time.h>
#include <esp_ota_ops.h>
#include <esp_mac.h>
// Registro MR del W5500, para reiniciarlo por software (reset_ethernet_module()). Keypad.h
// define OPEN y CLOSED, que w5100.h usa como nombres de constantes: se suspenden mientras se
// incluye.
#pragma push_macro("OPEN")
#pragma push_macro("CLOSED")
#undef OPEN
#undef CLOSED
#include <utility/w5100.h>
#pragma pop_macro("CLOSED")
#pragma pop_macro("OPEN")

//========================= Variables Globales =========================//

/// Puntero a la pantalla principal.
static Screen *screen;
/// Puntero a la impresora.
static Printer *printer;
/// Puntero al sensor LLS.
static LLS *lls_device;
/// Puntero al dispositivo RFID.
static MT124 *rfid_device;
/// Cliente HTTP para envio de eventos sobre Ethernet.
static Ethernet_HTTP *http_client;
/// Cliente WebSocket sobre Ethernet.
static Ethernet_SocketIO *websocket_client;
/// Objeto para el control del RTC DS3231.
static DS3231 rtc;
/// Objeto para parsear JSONs
static JSON_Parser parser;

//========================= Handles de Tareas =========================//

/// Handle para la tarea de la pantalla.
static TaskHandle_t Screen_Task_Handle;
/// Handle para la tarea general.
static TaskHandle_t General_Task_Handle;
/// Handle para conexion HTTP.
static TaskHandle_t HTTP_Task_Handle;
/// Handle para conexcion websocket.
static TaskHandle_t Websocket_Task_Handle;
/// Handle para la queue de los relays
static QueueHandle_t Relay_Queue;
/// Handle para el queue de eventos
static QueueHandle_t Event_Queue;
/// Handle para el eque de actualizacon de producto.
static QueueHandle_t Update_Queue;
/// Handle para guardar datos en la SD.
static QueueHandle_t SD_Write_Queue;
/// Handle para leer datos de la SD.
static QueueHandle_t SD_Read_Queue;
/// Handle para enviar flag de lectura de SD.
static QueueHandle_t SD_Read_Flag_Queue;
/// Mutex para acceso concurrente a la pantalla.
static SemaphoreHandle_t screen_mutex;
/// Mutex para acceso concurrente al cliente HTTP.
static SemaphoreHandle_t http_mutex;
/// Mutex para acceso concurrente al bus I2C (Wire).
SemaphoreHandle_t i2c_mutex;
/// Grupo de eventos para suspender tareas.
static EventGroupHandle_t suspend_task_group;

//========================= Variables de Configuración =========================//

/// Factor de calibración del caudalímetro.
static float k_factor = 0.250f;
/// Ajuste fino del volumen (1.0 = sin ajuste). Antes, con 1.017915, compensaba el
/// escurrimiento; ahora el escurrimiento se mide, y ese valor lo cobraría dos veces.
static float offset = 1.0f;
/// Precio del producto
static float price = 20.0f;
/// Brillo de la pantalla.
static uint8_t brightness = 100;
/// Valor ASCII del sensor LLS.
static uint8_t lls_ascii = 0;
/// Nivel máximo de combustible.
static uint16_t max_fuel_level = 4095;
/// Número de ticket actual.
static uint32_t ticket_number = 0;
/// Numero de usuarios registrados
static int number_of_users = 0;
/// ID del cliente.
static uint32_t client_id = 0;
/// ID del producto.
static uint32_t product_id = 0;

/// Estado del controlador de la pantalla.
static status display_status = Device::NO_DEVICE_ERROR;

/// Estado del controlador de la impresora.
static status printer_status = Device::NO_DEVICE_ERROR;

/// Contador de pulsos del caudalímetro.
static volatile uint64_t flow_counter = 0;

//========================= Escurrimiento y consola de calibración =========================//

/// Se siguen contando pulsos después de cerrar las válvulas: el combustible que sigue
/// pasando por el medidor mientras cierran y se detiene la bomba (escurrimiento).
static volatile bool afterflow_active = false;
/// millis() al cerrar las válvulas.
static unsigned long afterflow_start_ms = 0;
/// millis() del último pulso contado durante el escurrimiento.
static unsigned long afterflow_last_pulse_ms = 0;
/// Pulsos al cerrar las válvulas.
static uint64_t afterflow_start_count = 0;
/// Último valor del contador visto durante el escurrimiento.
static uint64_t afterflow_last_count = 0;
/// Indica si ya se midió algún escurrimiento desde el arranque.
static bool afterflow_measured = false;
/// El escurrimiento en curso es de una calibración (al terminar se muestra el total en pantalla).
static bool afterflow_calibration = false;
/// Pulsos del último escurrimiento medido.
static uint32_t last_afterflow_pulses = 0;
/// Duración (ms) del último escurrimiento medido, hasta su último pulso.
static uint32_t last_afterflow_ms = 0;
/// Pulsos del último vertido (despacho o calibración), para el comando "ajuste".
static uint64_t last_pour_pulses = 0;
/// Folio del último vertido si fue un despacho; 0 si fue una calibración.
static uint32_t last_pour_ticket = 0;
/// La consola de calibración está activa: solo en la pantalla de calibración.
static bool calibration_console = false;
/// Aviso de config_parameters() si al arrancar /Parametros.txt se restauró o se corrigió.
static char parameters_note[96] = "";
/// Tiempo mínimo (ms) que se cuenta el escurrimiento después de cerrar las válvulas.
static unsigned long afterflow_min_ms = AFTERFLOW_MIN_MS;
/// Pasado el mínimo, el escurrimiento termina tras este tiempo (ms) sin pulsos.
static unsigned long afterflow_quiet_ms = AFTERFLOW_QUIET_MS;

static bool trigger_fw_update[3] = { false, false, false };

//========================= Configuración de Red =========================//

/// Dirección MAC para Ethernet. config_ethernet() pone la MAC de Ethernet de fábrica del ESP32;
/// esta, la del ejemplo de Arduino, solo queda si no se puede leer. Antes la usaban todos los
/// equipos: dos en la misma red recibían la misma IP del DHCP y se quitaban el tráfico.
static uint8_t ethernet_mac_address[] = { 0xDE, 0xAD, 0xBE, 0xEF, 0xFE, 0xED };

/// Dirección IP estática.
static IPAddress ip(192, 168, 137, 55);

/// Servidor DNS.
static IPAddress dns_server(8, 8, 8, 8);

/// Puerta de enlace.
static IPAddress gateway(192, 168, 137, 1);

/// Máscara de subred.
static IPAddress subnet(255, 255, 255, 0);

/// Puerto de comunicación con la plataforma (se lee de /Parametros.txt).
static uint16_t port = 443;

/**
 * @brief Indica si las peticiones a la plataforma van cifradas.
 * Con el puerto 443 se usa HTTPS; con cualquier otro (p. ej. 80) van por HTTP plano.
 * Las descargas de firmware desde GitHub siempre usan HTTPS.
 */
static inline bool use_tls() { return port == 443; }

//========================= Variables de Estado de Periféricos =========================//

/// Estado de salida satelital.
static uint8_t sat_out = 0;
/// Estado de conexión de la impresora.
static uint8_t printer_connected = 1;
/// Nivel de combustible leído por LLS.
static uint16_t lls_fuel_level = 0;
/// Temperatura leída por LLS.
static int8_t lls_temp = 0;
/// Datos del RTC.
static uint8_t rtc_data[7] = { 0 };
/// Último día leído del RTC.
static uint8_t last_rtc_day;
/// Último día en el que se sincronizó el RTC interno de la pantalla.
static uint8_t last_display_rtc_sync_day = 0xFF;
/// Voltaje de la batería.
static float voltage = 12.0;
/// Estado de gabinete abierto.
static bool open_cabinet = false;
/// Identificador del tag validado, entre comillas, tal como está registrado en la plataforma.
static char str_tag[TAG_ID_SIZE + 2] = "";
/// Bandera de despacho en curso.
static bool dispatching = false;
/// Bandera de calibración en curso.
static bool calibrating = false;
/// Bandera de RTC listo.
static bool rtc_ready   = false;
/// Estado de la conexión del módulo Ethernet
static bool ethernet_begin = false;
/// IP que asignó el DHCP. Si el W5500 regresa otra, se reinició o perdió su configuración.
static IPAddress ethernet_ip;

// Peticiones a la plataforma sin respuesta con el cable conectado (ver
// note_platform_result() y check_platform_reachability()). Solo se tocan con http_mutex tomado.

/// Peticiones seguidas a la plataforma sin respuesta; 0 = la plataforma responde.
static uint32_t platform_fail_count = 0;
/// millis() de la primera petición sin respuesta de la racha.
static unsigned long platform_fail_since = 0;
/// Ya se reinició el W5500 en esta racha.
static bool network_reinit_done = false;
/// millis() del último reinicio del W5500 por falta de respuesta.
static unsigned long network_reinit_millis = 0;
/// Ya se registró que el equipo se reiniciará en cuanto esté en reposo.
static bool network_restart_logged = false;

/// Valor de network_restart_magic que indica que network_restart_count es válido.
static constexpr uint32_t NETWORK_RESTART_MAGIC = 0x4E455452;
/// Sobrevive a ESP.restart(); al encender trae basura y setup() lo reinicia.
static RTC_NOINIT_ATTR uint32_t network_restart_magic;
/// Reinicios seguidos por falta de respuesta de la plataforma: duplica la espera del siguiente.
static RTC_NOINIT_ATTR uint8_t network_restart_count;
/**
 * @brief Estado de una alerta con tiempo mínimo, histéresis y límite de frecuencia.
 *        Lo actualiza update_alert() en cada vuelta de General_Task.
 */
struct alert_state
{
  bool armed = true;                ///< Se puede mandar. Se deshabilita al mandarla.
  bool active = false;              ///< La condición estaba presente en la muestra anterior.
  unsigned long active_since = 0;   ///< millis() desde que la condición está presente sin interrupción.
  bool cleared = false;             ///< La condición estaba despejada en la muestra anterior.
  unsigned long cleared_since = 0;  ///< millis() desde que la condición está despejada sin interrupción.
  bool sent = false;                ///< Ya se mandó al menos una vez desde el arranque.
  unsigned long last_sent = 0;      ///< millis() del último envío.
  bool held = false;                ///< Ya se registró en el log que el límite de frecuencia la retiene.
};

/// Resultado de update_alert().
enum alert_action
{
  ALERT_IDLE,     ///< Nada que hacer.
  ALERT_SEND,     ///< Mandar la alerta ahora.
  ALERT_REARMED,  ///< Se volvió a habilitar (solo para el log).
  ALERT_HELD      ///< Se confirmó, pero el límite de frecuencia la retiene (solo para el log, una vez).
};

/// Alerta de batería baja.
static alert_state low_battery_alert;
/// Bandera para envar evento de gabinete abierto.
static bool open_cabinet_event_flag = false;
/// Alerta de impresora desconectada.
static alert_state printer_alert;
/// Bandera para enviar evento de lector RFID desconectado.
static bool rfid_disconnected_event_flag = false;
///
bool printing = false;
/// Bandera para diferir la impresión fuera del callback I2C.
static bool pending_print = false;
/// Datos del despacho pendiente de imprimir.
static char pending_print_data[160] = "";
/// Tipo de impresión pendiente (0 = último ticket, 1 = reimpresión, 2 = ticket del día).
static int pending_print_args = 0;

#ifndef debug_mode  
  /// Punteros a los datos del RTC para el logger.
  uint8_t *log_rtc[6] = { &rtc_data[0], &rtc_data[1],  &rtc_data[2], &rtc_data[4], &rtc_data[5], &rtc_data[6] }; 
#endif

//========================= Buffers y Parámetros de Usuario/Negocio =========================//

static char mac_address[13] = "";
static char server[SERVER_SIZE] = "";
static char printer_mac_address[PRINTER_MAC_SIZE] = "";
static char business_name[BUSINESS_NAME_SIZE] = "";
static char business_address[BUSINESS_ADDR_SIZE] = "";
static char business_area[BUSINESS_AREA_SIZE] = "";
static char business_city[BUSINESS_CITY_SIZE] = "";
static char business_state[BUSINESS_STATE_SIZE] = "";
static char business_postal_code[BUSINESS_POST_SIZE] = "";
static char business_RFC[BUSINESS_RFC_SIZE] = "";
static char product[PRODUCT_SIZE] = "";

/// Arreglo de punteros a los parámetros principales.
static char *parameters[] = 
{
  server, printer_mac_address, business_name, business_address, 
  business_area, business_city, business_state, 
  business_postal_code, business_RFC, product
};

static const uint8_t parameters_sizes[] =
{
  SERVER_SIZE, PRINTER_MAC_SIZE, BUSINESS_NAME_SIZE, BUSINESS_ADDR_SIZE, BUSINESS_AREA_SIZE, 
  BUSINESS_CITY_SIZE, BUSINESS_STATE_SIZE, BUSINESS_POST_SIZE, BUSINESS_RFC_SIZE, PRODUCT_SIZE
};

static char user_names[MAX_NUMBER_OF_USERS][USER_NAME_SIZE] = { 0 };
static char passwords[MAX_NUMBER_OF_USERS][USER_PSWD_SIZE] = { 0 };
static int user_ids[MAX_NUMBER_OF_USERS];
static char *active_user = nullptr;
static char *active_password = nullptr;
static int user_index = 0;

/// Usuario de la plataforma con acceso al equipo.
struct user_record
{
  int id;
  char password[USER_PSWD_SIZE];
  char name[USER_NAME_SIZE];
};

/// Tag registrado en la plataforma para el cliente del dispositivo.
struct tag_record
{
  int id;
  char identifier[TAG_ID_SIZE];
  bool limited;                   ///< true: solo despacha con una asignación de litros vigente y con saldo.
};

/**
 * Asignación de litros de un tag con límite. Las cantidades van en centésimas de litro,
 * igual que en el evento de despacho ("%u.%02u"), para que lo que se descuenta aquí sea
 * exactamente lo que se le resta a la plataforma.
 */
struct allocation_record
{
  uint32_t id;                    ///< Id de la asignación (viaja en el evento como idAsignacion).
  int tag_id;                     ///< tag.id en la plataforma.
  char identifier[TAG_ID_SIZE];   ///< tag.identificador.
  int32_t liters;                 ///< Litros asignados.
  int32_t consumed;               ///< Consumidos según la última descarga (incluye todos los despachos ya confirmados).
  int32_t pending;                ///< Despachado en este equipo que la plataforma todavía no confirma (201).
  uint32_t start_date;            ///< fechaInicio como AAAAMMDD (inclusive).
  uint32_t end_date;              ///< fechaFin como AAAAMMDD (inclusive).
};

/**
 * Última lista de usuarios conocida (descargada, recibida por Socket.IO o leída
 * de la SD). Se copia a user_ids/passwords/user_names en check_password(), sin
 * sesión abierta, para que una descarga no cambie los datos del usuario activo
 * a media sesión (tickets y eventos los leen por su índice).
 */
static user_record latest_users[MAX_NUMBER_OF_USERS] = {};
static int latest_users_count = 0;
static bool users_update_pending = false;

/// Tags registrados. Sin lista (tags_available en false) no se permite despachar.
static tag_record tags[MAX_NUMBER_OF_TAGS] = {};
static int number_of_tags = 0;
static bool tags_available = false;

/**
 * Validación del tag para despachar (validarTag de /api/dispositivos), guardada en
 * /validar-tag.txt. La escribe HTTP_Task (sync_device()) y Screen_Task la copia a la pantalla;
 * cada despacho la fija al presionar "iniciar" (Screen::latch_tag_validation()).
 */
static volatile bool tag_validation_enabled = TAG_VALIDATION_DEFAULT;

/**
 * Asignaciones de litros de este dispositivo, una vigente por tag. Sin conexión se despacha
 * con la última descarga y lo despachado se descuenta aquí (allocation_record::pending).
 */
static allocation_record allocations[MAX_NUMBER_OF_ALLOCATIONS] = {};
static int number_of_allocations = 0;

/// Resultado de buscar un tag leído en la lista de tags registrados.
typedef enum : uint8_t
{
  TAG_REGISTERED,       ///< El tag está registrado (y, si tiene límite, tiene saldo): se puede despachar.
  TAG_NOT_REGISTERED,   ///< Hay lista, pero el tag no está en ella.
  TAG_NO_LIST,          ///< No hay lista de tags descargada ni guardada en la SD.
  TAG_NO_ALLOCATION,    ///< El tag tiene límite y no tiene asignación vigente hoy (vencida, futura o cancelada).
  TAG_NO_BALANCE        ///< El tag tiene límite y su asignación vigente ya no tiene saldo.
} tag_status_t;

/// Mensajes de la pantalla de despacho cuando se rechaza un tag (hasta DISPLAY_MESSAGE_LENGTH caracteres).
static const char *unregistered_tag_message = "Tag desconocido";
static const char *no_tag_list_message      = "Sin lista tags";
static const char *no_allocation_message    = "Sin asignacion";
static const char *no_balance_message       = "Saldo agotado";
/// En una pausa, se leyó un tag distinto al que inició el despacho.
static const char *other_tag_message        = "Tag diferente";

/// Mutex para las listas de usuarios y tags (las usan las cuatro tareas).
static SemaphoreHandle_t lists_mutex;

/// Buffer para las respuestas de la plataforma. Solo lo usa HTTP_Task.
static uint8_t platform_buffer[PLATFORM_BUFFER_SIZE];

/// Parámetros que se imprimen en el ticket.
static char *ticket_string_parameters[] =
{
  business_name, business_address, business_area, business_city, 
  business_state, business_postal_code, business_RFC, active_user
};

/// Tamaños de los strings para el ticket.
static const uint8_t ticket_string_sizes[] = 
{
  BUSINESS_NAME_SIZE, BUSINESS_ADDR_SIZE, BUSINESS_AREA_SIZE, BUSINESS_CITY_SIZE, 
  BUSINESS_STATE_SIZE, BUSINESS_POST_SIZE, BUSINESS_RFC_SIZE, USER_NAME_SIZE
};

/// Direcciones de memoria para mostrar información del ticket en pantalla.
static const uint16_t display_ticket_info_addresses[] =
{
  DISPLAY_BUSINESS_NAME_ADDRESS, DISPLAY_BUSINESS_ADDR_ADDRESS, DISPLAY_BUSINESS_CITY_ADDRESS, 
  DISPLAY_BUSINESS_STATE_ADDRESS, DISPLAY_BUSINESS_POSTAL_ADDRESS, DISPLAY_BUSINESS_RFC_ADDRESS
};

/// Información del ticket a mostrar en pantalla.
static char *display_ticket_info[] =
{
  business_name, business_address, business_city, 
  business_state, business_postal_code, business_RFC
};

/// Header personalizado para WebSocket.
static const char *websocket_identifier = "identificador";
/// Campo con la API key al unirse al namespace, para que la plataforma autentique el socket.
static const char *websocket_api_key_field = "apikey";
/// Namespace del dispositivo.
static const char *socket_io_device_namespace = "/device";
/// Namespace de actualizaciones.
static const char *socket_io_update_namespace = "/actualizacion";
/// Valor del header personalizado.
static const char *device_name = (const char *)&mac_address[0];
/// Evento de actualización de producto.
static const char *product_update_event = "productoActualizado";
/// Evento de actualización de usuario.
static const char *user_update_event = "usuarioActualizado";
/// Evento de actualización de firmware.
static const char *firmware_update_event = "actualizacionFirmware";
/// Evento de estado de actualización de fimrware.
static const char *firmware_update_state_event = "resultadoActualizacionFirmware";
/// Evento de conexión de dispositivo.
static const char *device_connected_event = "deviceConnected";
/// Evento de cambio de una asignación de litros o del límite de un tag (payload vacío).
static const char *allocation_update_event = "asignacionActualizada";
/// Evento de cambio en la configuración del dispositivo, p. ej. validarTag (payload vacío).
static const char *device_config_event = "configuracionActualizada";
/// Evento de API key creada o rotada desde la plataforma.
static const char *api_key_event = "apiKey";

/// Token de github
static char github_token[GITHUB_TOKEN_SIZE] = "";

/// Versión actual del firmware ESP32.
static char current_esp32_fw_v[10] = "";

/// Versión actual del firmware del controlador del display.
static char current_display_fw_v[10] = "";

/// Versión actual del firmware del controlador de la impresora.
static char current_printer_fw_v[10] = "";

/// Arrays para guardar los parametros de Github y las posiciones en el archivo.
static char *github_parameters[] = { github_token, current_esp32_fw_v, current_display_fw_v, current_printer_fw_v };
static const uint8_t github_param_pos[] = { GITHUB_TOKEN_POS, ESP32_FW_VERSION_POS, DISPLAY_FW_VERSION_POS, PRINTER_FW_VERSION_POS };
static const uint8_t github_param_sizes[] = { GITHUB_TOKEN_SIZE, sizeof(current_esp32_fw_v), sizeof(current_display_fw_v), sizeof(current_printer_fw_v)};

/// Ruta a los archivos de firmware.
static const char *firmware_paths[3] = { ESP32_FW_PATH, DISPLAY_FW_PATH, PRINTER_FW_PATH };

/// Archivo temporal de descarga: el binario pasa a su ruta final solo si llegó completo.
static const char *fw_download_tmp_path = "/firmwares/download.tmp";

/**
 * @brief Versión descargada de cada componente que todavía no se aplica.
 *
 * Se guarda en /github.txt hasta que se flashea (commit_fw_version()). Antes se guardaba al
 * descargar y un flasheo fallido ya no se reintentaba. Vacía cuando el binario de la SD no
 * viene de una descarga (recuperación de un ATmega sin app).
 */
static char pending_fw_versions[3][10] = { "", "", "" };

/// Host de la API de GitHub. Se resuelve por DNS y el nombre también se usa para SNI y para validar el certificado.
static const char *github_api_host = "api.github.com";

/// Endpoint para descargar los archivos de firmware desde Github.
static const char *branches_endpoint = "/repos/aortiz-sudo/firmware_repository/contents";

/// Entorno de PlatformIO cuyo binario del ESP32 corresponde a esta variante de pantalla (ver platformio.ini).
#if DISPLAY_HAS_INTERNAL_RTC
  #define ESP32_FW_ENV "esp32_release"
#else
  #define ESP32_FW_ENV "esp32_release_legacy"
#endif

static const char *firmwares_endpoints[3] = { "/.pio/build/" ESP32_FW_ENV "/firmware.bin",
                                              "/.pio/build/display_release/display.bin",
                                              "/.pio/build/printer_release/printer.bin" };

/// Prefijo del tag de cada componente en firmware_repository: la versión X del ESP32 está en el tag "esp32-X".
static const char *firmware_tag_prefixes[3] = { "esp32-", "display-", "printer-" };
static char api_key[72];
/// Última API key que funcionó, mientras se comprueba la que mandó la plataforma (check_new_api_key()).
static char previous_api_key[sizeof(api_key)] = "";
/// La plataforma mandó una API key nueva y todavía no se comprueba. Se lee y escribe con http_mutex.
static bool api_key_check_pending = false;
static char ca_cert[CA_CERT_SIZE] = { 0 };
static char data_endpoint[32] = "/api/data/";
static char product_endpoint[32] = "/api/productos";
static char tags_endpoint[32] = "/api/tags";
static char allocations_endpoint[32] = "/api/asignaciones";
static char device_endpoint[32] = "/api/dispositivos";
static char users_endpoint[32] = "/api/usuarios?cliente=";



static char dispatches[MAX_NUMBER_OF_DISPATCHES][128] = { 0 };
static ticket_struct tickets[MAX_NUMBER_OF_DISPATCHES] = { 0 };
 
//========================= Prototipos de Funciones =========================//

/** @brief Callback del estado inicial de la pantalla. @param p_info Datos del estado. @param args Argumentos adicionales. */
void initial(uint8_t *p_info, int args);
/** @brief Valida la contraseña ingresada en el estado de inicio de sesión. @param p_password Datos con la contraseña. @param args Argumentos adicionales. */
void check_password(uint8_t *p_password, int args);
/** @brief Imprime el último ticket (callback del menú de reimpresión). @param p_last_ticket Datos del ticket. @param args Argumentos adicionales. */
void print_ticket(uint8_t *p_last_ticket, int args);
/** @brief Ejecuta la impresión del ticket actual. */
void execute_print_ticket();
/** @brief Procesa los datos de calibración del caudalímetro. @param p_calibration_data Datos de calibración. @param args Argumentos adicionales. */
void calibrate(uint8_t *p_calibration_data, int args);
/** @brief Maneja el despacho de combustible. @param p_disptached_volume Volumen despachado. @param args Argumentos adicionales. */
void dispatch(uint8_t *p_disptached_volume, int args);
/** @brief Actualiza la fecha y hora a partir de la entrada del usuario. @param p_rtc_info Datos de fecha y hora. @param args Argumentos adicionales. */
void rtc_info(uint8_t *p_rtc_info, int args);
/** @brief Actualiza el precio del producto. @param p_price_info Datos del precio. @param args Argumentos adicionales. */
void price_info(uint8_t *p_price_info, int args);
/** @brief Configura/muestra la información del negocio en el ticket. @param p_business_info Datos del negocio. @param args Argumentos adicionales. */
void show_ticket_info(uint8_t *p_business_info, int args);
/** @brief Ajusta el brillo de la pantalla. @param p_brightness Valor de brillo. @param args Argumentos adicionales. */
void brightness_info(uint8_t *p_brightness, int args);

/** @brief Obtiene y formatea la dirección MAC del módulo Bluetooth de la impresora. @param p_mac_address Cadena con la dirección MAC. */
void get_mac_address(const char *p_mac_address);
/** @brief Procesa la tecla presionada y actualiza el estado de la pantalla. @param p_key Tecla presionada. */
void manage_screen(char p_key);
/** @brief Muestra en pantalla las variables actuales del sistema. */
void show_variables();
/** @brief Actualiza la fecha y hora mostradas en la pantalla. @param p_display_write true para escribir en la pantalla. */
void update_display_rtc(bool p_display_write = true);
/** @brief Sincroniza el RTC interno de la pantalla con el RTC del sistema (escritura puntual). */
void sync_display_rtc();
/** @brief Carga los parámetros generales desde la tarjeta SD. */
void config_parameters();
/** @brief Carga los usuarios registrados desde la tarjeta SD. */
void config_users();
/** @brief Lee la API key desde la tarjeta SD. */
void read_api_key();
/** @brief Lee el certificado SSL raíz (CA) desde la tarjeta SD. */
void read_ca_cert();
/** @brief Carga los parámetros de GitHub (token y versiones de firmware) desde la SD. */
void config_github();
/** @brief Lee el sensor del gabinete con antirrebote y lo pasa a la pantalla. */
void read_cabinet();
/** @brief Lee y escribe el estado de las entradas y salidas del sistema. */
void read_write_ios();
/** @brief Controla el estado de los relevadores. @param p_relay_states Arreglo con el estado de cada relevador. */
void relay_control(uint8_t p_relay_states[3]);
/** @brief Carga de /escurrimiento.txt los tiempos del escurrimiento. */
void config_afterflow();
/** @brief Guarda en /escurrimiento.txt los tiempos del escurrimiento. */
void save_afterflow_times();
/** @brief Empieza a contar el escurrimiento al cerrar las válvulas (si no se estaba contando ya y no está desactivado). */
void begin_afterflow();
/** @brief Revisa, sin bloquear, si terminó el escurrimiento; si terminó, lo reporta. */
void update_afterflow();
/** @brief Espera a que termine el escurrimiento en curso. */
void wait_afterflow();
/** @brief Muestra en el campo "flujo medido" de la pantalla de calibración el total de pulsos × K × offset. */
void show_calibration_total();
/** @brief Guarda un factor en /Parametros.txt con 6 decimales. @param p_value Valor. @param p_position Renglón del parámetro (K_FACTOR_POS u OFFSET_POS). */
void save_factor(float p_value, uint8_t p_position);
/** @brief Escribe una línea en la consola de calibración, solo si está activa. @param p_text Texto. */
void console_println(const char *p_text);
/** @brief Reporta un dato de calibración en la consola y en el log. @param p_text Texto. */
void calibration_report(const char *p_text);
/** @brief Activa la consola en la pantalla de calibración y ahí silencia el resto del log. */
void update_calibration_console();
/** @brief Lee las líneas recibidas por el puerto serie y ejecuta los comandos de la consola. */
void serial_commands();
/** @brief Ejecuta un comando de la consola de calibración. @param p_line Línea recibida. */
void process_console_command(char *p_line);
/** @brief Muestra en la consola K, offset, el último vertido y el último escurrimiento. */
void print_calibration_status();
/** @brief Escribe en texto los tiempos del escurrimiento. @param p_text Buffer destino. @param p_size Tamaño del buffer. */
void format_afterflow_times(char *p_text, size_t p_size);
/** @brief Verifica si se solicitó un reinicio del sistema. */
void check_reset();
/** @brief Verifica el estado de conexión de la impresora. */
void check_printer();
/** @brief Obtiene los datos del sensor de nivel de combustible (LLS). */
void get_lls_data();
/** @brief Obtiene los datos del lector RFID. */
void get_rfid_data();
/** @brief Construye la estructura de información para guardar datos en la SD. @param p_path Ruta del archivo. @param p_data Datos a guardar. @param p_save_type Tipo de guardado. @param p_pos Posición del dato. @param p_delete Indica si se elimina el contenido previo. */
void build_sd_info(const char *p_path, const char *p_data, save_type_t p_save_type, uint8_t p_pos = 0, bool p_delete = false);
/** @brief Guarda en la tarjeta SD los datos pendientes en la cola. */
void save_to_sd();
/** @brief Envía un evento al servidor. @param p_json Estructura con la información del evento. @return true si se envió correctamente. */
bool send_data(json_event_struct *p_json);
/** @brief Envía una cadena JSON de evento al servidor. @param p_json Cadena JSON a enviar. @return true si se envió correctamente. */
bool send_data(const char *p_json);
/** @brief Envía una actualización al servidor. @param p_json Estructura con la información de la actualización. @return true si se envió correctamente. */
bool update_data(json_update_struct *p_json);
/** @brief Envía una actualización JSON a un endpoint específico. @param p_json Cadena JSON a enviar. @param p_endpoint Endpoint destino. @return true si se envió correctamente. */
bool update_data(const char *p_json, const char *p_endpoint);
/** @brief Genera y encola un evento del sistema. @param p_event Tipo de evento. @param p_use_password Indica si se incluye la contraseña. @param p_quantity Cantidad asociada al evento. @param p_use_tag Indica si se incluye el tag RFID. @param p_allocation_id Asignación de litros aplicada al despacho, o 0. */
void trigger_event(json_event p_event, bool p_use_password = false, float p_quantity = 0, bool p_use_tag = false, uint32_t p_allocation_id = 0);
/** @brief Genera y encola una actualización del sistema. @param p_update Tipo de actualización. @param p_price Nuevo precio. @param p_product Producto asociado. @param p_id Identificador de la entidad. */
void trigger_update(json_update p_update, const char *p_price, const char *p_product, uint32_t p_id);
/** @brief Revisa y procesa la cola de eventos. */
void check_events();
/** @brief Revisa y procesa la cola de actualizaciones. */
void check_updates();
/** @brief Envía los eventos pendientes guardados en la tarjeta SD. */
void send_last_events();
/** @brief Gestiona la generación y envío de eventos del sistema. */
void events();
/** @brief Descarga de la plataforma el cliente del dispositivo, los usuarios, los tags y el precio. @return true si se descargaron las listas de usuarios y de tags. */
bool sync_platform_data();
/** @brief Hace un GET a la plataforma y deja la respuesta en platform_buffer. @param p_endpoint Endpoint con su query string. @param p_status Si no es nullptr, recibe el código HTTP (o el error negativo) de la respuesta. @return Respuesta terminada en nulo, o nullptr si falló. */
const char *platform_get(const char *p_endpoint, int *p_status = nullptr);
/** @brief Comprueba con la plataforma la API key que llegó por el evento apiKey: la guarda en la SD si funciona, o vuelve a la anterior si la rechaza (401). */
void check_new_api_key();
/**
 * @brief Ubica la lista de una respuesta de la plataforma.
 * @details La versión anterior la regresa en data y la nueva en data.elementos
 *          (usuarios, tags y productos); las asignaciones vienen en data.
 * @param p_json Respuesta de platform_get().
 * @return Apuntador al "[" de la lista, o nullptr si no hay lista.
 */
const char *find_platform_list(const char *p_json);
/** @brief Consulta el registro del dispositivo por su MAC y actualiza el id de cliente. @return true si el dispositivo está registrado. */
bool sync_device();
/** @brief Descarga los usuarios del cliente con acceso al equipo. @return true si la descarga fue válida. */
bool sync_users();
/** @brief Descarga los tags activos del cliente. @return true si la descarga fue válida. */
bool sync_tags();
/** @brief Descarga el producto del cliente y actualiza su nombre y precio. @return true si se encontró el producto. */
bool sync_product();
/** @brief Interpreta la validación del tag ("true"/"1" o "false"/"0"). @param p_text Texto. @param p_value Valor leído. @return false si el texto no es ninguno de esos. */
static bool parse_tag_validation(const char *p_text, bool *p_value);
/** @brief Carga la validación del tag guardada en /validar-tag.txt, o TAG_VALIDATION_DEFAULT. */
void config_tag_validation();
/** @brief Carga los tags guardados en la tarjeta SD. */
void config_tags();
/** @brief Copia la última lista de usuarios a las listas de inicio de sesión. Solo se llama sin sesión abierta. */
void apply_pending_users();
/** @brief Reescribe /usuarios.txt con la última lista de usuarios y actualiza su número en /Parametros.txt. */
void save_users_to_sd();
/** @brief Reescribe /tags.txt con la lista de tags. */
void save_tags_to_sd();
/** @brief Busca un tag leído en la lista de tags registrados. @param p_tag Tag leído. @param p_record Copia del tag registrado. @return Resultado de la búsqueda. */
tag_status_t find_tag(const char *p_tag, tag_record *p_record);
/** @brief Descarga las asignaciones de litros de este dispositivo. @return true si la descarga fue válida. */
bool sync_allocations();
/** @brief Descarga los tags y las asignaciones (aviso asignacionActualizada y cada 30 min). */
void sync_limits();
/** @brief Carga las asignaciones guardadas en la tarjeta SD. */
void config_allocations();
/** @brief Reescribe /asignaciones.txt con las asignaciones y su consumo local. */
void save_allocations_to_sd();
/** @brief Valida un tag registrado contra su asignación de litros. @param p_tag Tag registrado. @param p_allocation_id Asignación que se aplica, o 0 si el tag no tiene límite. @param p_liters Litros disponibles, o -1 si el tag no tiene límite. @return TAG_REGISTERED si se puede despachar; TAG_NO_ALLOCATION o TAG_NO_BALANCE si no. */
tag_status_t check_allocation(const tag_record *p_tag, uint32_t *p_allocation_id, float *p_liters);
/** @brief Descuenta de una asignación lo despachado en este equipo. @param p_allocation_id Asignación. @param p_centiliters Centésimas de litro despachadas. */
void add_pending_consumption(uint32_t p_allocation_id, int32_t p_centiliters);
/** @brief Marca como recibido por la plataforma lo despachado de una asignación. @param p_allocation_id Asignación. @param p_centiliters Centésimas de litro confirmadas. */
void confirm_consumption(uint32_t p_allocation_id, int32_t p_centiliters);
static int32_t parse_centiliters(const char *p_text);
static void confirm_batch_consumption(const char *p_json);
/** @brief Compara dos identificadores de tag (los numéricos por valor). @return true si son el mismo tag. */
bool same_tag(const char *p_tag_a, const char *p_tag_b);
/** @brief Busca el nombre de un usuario por su id. @param p_user_id Id del usuario. @return Nombre del usuario, o cadena vacía si no está. */
const char *user_name_by_id(int p_user_id);
/** @brief Construye la cadena con la información de un despacho. @param p_dispatch_str Buffer destino. @param p_liters Litros despachados. */
void build_dispatch_string(char p_dispatch_str[160], float p_liters);
/** @brief Revisa los despachos guardados en la tarjeta SD. @param init Indica si es la inicialización. */
void check_dispatches(bool init = false);
/** @brief Sube el folio al del último despacho guardado si el de /Parametros.txt quedó atrás. */
void sync_ticket_number();
/** @brief Copia un archivo a su ubicación de respaldo. @param p_main_path Ruta del archivo original. @param p_backup_path Ruta del respaldo. */
void copy_backup(const char *p_main_path, const char *p_backup_path);
/** @brief Construye la estructura de un ticket a partir de la cadena de despacho. @param p_ticket Estructura de ticket destino. @param p_dispatch_str Cadena con los datos del despacho. @param p_rtc Datos de fecha y hora. */
void build_ticket(ticket_struct *p_ticket, const char *p_dispatch_str, uint8_t *p_rtc);
/** @brief Configura los pines de entrada/salida del sistema. */
void config_io_pins();
/** @brief Configura el logger del sistema. */
void config_logger();
/** @brief Configura la conexión Ethernet. */
void config_ethernet();
/** @brief Revisa el enlace, la IP del W5500 y la renovación DHCP; sin IP, la pide (como máximo cada ETHERNET_DHCP_RETRY_MS). Con http_mutex tomado. @return true si hay enlace e IP. */
bool check_ethernet_link();
/** @brief Pide IP por DHCP y deja ethernet_begin y ethernet_ip. Con http_mutex tomado (o desde setup()). @return true si se obtuvo IP. */
static bool start_ethernet();
/** @brief Reinicia el W5500 por software y vuelve a pedir IP. Con http_mutex tomado. @param p_reason Motivo, para el log. */
static void reset_ethernet_module(const char *p_reason);
/** @brief Registra el resultado de una petición a la plataforma para check_platform_reachability(). Con http_mutex tomado. @param p_code Código HTTP o error negativo de la librería. */
static void note_platform_result(int p_code);
/** @brief Si la plataforma no responde con el cable conectado: reinicia el W5500 y, si no basta, el equipo (con la pantalla en reposo). Con http_mutex tomado, desde HTTP_Task. */
void check_platform_reachability();
/** @brief Arma el JSON con el que se envía o guarda un evento. @param p_event Evento. @param p_json Buffer destino. @param p_size Tamaño del buffer. @return true si cupo completo. */
static bool build_event_json(const json_event_struct *p_event, char *p_json, size_t p_size);
/** @brief Guarda un evento en /Eventos.txt sin intentar enviarlo; send_last_events() lo manda después. @param p_event Evento. */
static void store_event(const json_event_struct *p_event);
/** @brief Crea e inicializa las tareas de FreeRTOS. */
void config_tasks();
/** @brief Lee y procesa el core dump almacenado tras un reinicio inesperado. */
void read_core_dump();
/** @brief Verifica si hay actualizaciones de firmware disponibles. */
void check_firmware_updates();
/** @brief Revisa los disparadores de actualización de firmware. */
void check_firmware_triggers();
/** @brief Descarga un firmware desde un endpoint y lo guarda en un archivo. @param p_file Archivo destino. @param p_endpoint Endpoint de descarga. @return true si la descarga fue exitosa. */
bool download_firmware(File *p_file, const char *p_endpoint);
/** @brief Actualiza el firmware de la ESP32. @param p_file Archivo del firmware. @param p_file_size Tamaño del archivo. @return true si la actualización fue exitosa. */
bool update_esp32(File *p_file, size_t p_file_size);
/** @brief Quema un firmware a un dispositivo I2C (pantalla o impresora). @param device Dispositivo I2C destino. @param p_path Ruta del archivo de firmware. @return true si la operación fue exitosa. */
bool burn_firmware(I2C_Master_Device *device, const char *p_path);
/** @brief Informa al servidor el estado de la actualización de firmware. @param p_state Estado de la actualización. */
void send_update_state(bool p_state);

/* ========================= Funciones callback para eventos de Socket IO  =========================*/

/** @brief Callback de Socket.IO para actualizar un usuario. @param p_payload Carga útil con los datos del usuario. */
void update_user(const char *p_payload);
/** @brief Callback de Socket.IO para actualizar un producto. @param p_payload Carga útil con los datos del producto. */
void update_product(const char *p_payload);
/** @brief Callback de Socket.IO para actualizar el firmware del ESP32. @param p_payload Objeto con "version" en cualquiera de sus primeros 8 campos, o "" si el evento llegó sin objeto. */
void update_firmware(const char *p_payload);
/** @brief Callback de Socket.IO ejecutado cuando el dispositivo se conecta. @param payload Carga útil del evento de conexión. */
void device_connected(const char *payload);
/** @brief Callback de Socket.IO: cambió una asignación o el límite de un tag; pide descargar tags y asignaciones. @param p_payload Carga útil (vacía). */
void allocation_updated(const char *p_payload);
/** @brief Callback de Socket.IO: cambió la configuración del dispositivo (validarTag); pide volver a consultarlo. @param p_payload Carga útil (vacía). */
void device_config_updated(const char *p_payload);
/** @brief Callback de Socket.IO: se creó o rotó la API key del cliente; la guarda en la SD. @param p_payload {"apikey":"<idCliente>:<apikey>"}. */
void api_key_updated(const char *p_payload);

/* ========================= Funciones constructoras  =========================*/

/** @brief Construye y configura el dispositivo LLS. @param p_builder Constructor del dispositivo. @return Puntero al dispositivo construido. */
Device *build_lls_device(Device_Builder *p_builder);
/** @brief Construye y configura el dispositivo de pantalla. @param p_builder Constructor del dispositivo. @return Puntero al dispositivo construido. */
Device *build_screen_device(Device_Builder *p_builder);
/** @brief Construye y configura el lector RFID MT124. @param p_builder Constructor del dispositivo. @return Puntero al dispositivo construido. */
Device *build_mt124_device(Device_Builder *p_builder);
/** @brief Construye y configura el dispositivo de periféricos (impresora). @param p_builder Constructor del dispositivo. @return Puntero al dispositivo construido. */
Device *build_peripehals_device(Device_Builder *p_builder);
/** @brief Construye y configura el cliente HTTP. @param p_builder Constructor del cliente. @return Puntero al cliente construido. */
Global_Client *build_http_client(Global_Client_Builder *p_builder);
/** @brief Construye y configura el cliente Socket.IO. @param p_builder Constructor del cliente. @return Puntero al cliente construido. */
Global_Client *build_socketio_client(Global_Client_Builder *p_builder);

//========================= Arreglo de Funciones de Estado =========================//

state_callback_function state_callback_functions[14]
{
  initial, check_password, nullptr, nullptr, nullptr, print_ticket,
  nullptr, calibrate, nullptr, dispatch, rtc_info, price_info,
  show_ticket_info, brightness_info
};

//========================= Implementación de Funciones =========================//

/**
 * @brief ISR para el caudalímetro 1.
 */
void IRAM_ATTR isr_flowmeter_pin_1()
{
  //portENTER_CRITICAL_ISR(&flow_counter_spinlock);
  if(dispatching || calibrating || afterflow_active)
    flow_counter++;
  //portEXIT_CRITICAL_ISR(&flow_counter_spinlock);
}

/**
 * @brief ISR para el caudalímetro 2.
 */
void IRAM_ATTR isr_flowmeter_pin_2()
{
  //portENTER_CRITICAL_ISR(&flow_counter_spinlock);
  if(dispatching || calibrating || afterflow_active)
    flow_counter++;
  //portEXIT_CRITICAL_ISR(&flow_counter_spinlock);
}

/**
 * @brief ISR para el caudalímetro 3.
 */
/*void IRAM_ATTR isr_flowmeter_pin_3()
{
  if(dispatching || calibrating || afterflow_active)
    flow_counter++;
}*/

/**
 * @brief Tarea general del sistema: gestiona sensores, periféricos, eventos y E/S.
 * @param pvParameters Parámetros de la tarea (no utilizados).
 */
void General_Task(void *pvParameters)
{
  pinMode(FLOWMETER_PIN_1, INPUT);
  pinMode(FLOWMETER_PIN_2, INPUT);
  //pinMode(FLOWMETER_PIN_3, INPUT);

  attachInterrupt(digitalPinToInterrupt(FLOWMETER_PIN_1), isr_flowmeter_pin_1, FALLING);
  attachInterrupt(digitalPinToInterrupt(FLOWMETER_PIN_2), isr_flowmeter_pin_2, FALLING);
  //attachInterrupt(digitalPinToInterrupt(FLOWMETER_PIN_3), isr_flowmeter_pin_3, FALLING);

  MT124_Builder rfid_builder;
  LLS_Builder lls_builder;

  rfid_device = (MT124 *)build_mt124_device(&rfid_builder);
  lls_device = (LLS *)build_lls_device(&lls_builder);

  while(!rtc_ready) { vTaskDelay(1 / portTICK_PERIOD_MS); }

  check_dispatches(true);

  while(true)
  {
    EventBits_t trigger_bit = xEventGroupGetBits(suspend_task_group);

    if(trigger_bit & TRIGGER_BIT)
    {
      logger.log("Suspendiendo tarea: ");
      logger.logln(pcTaskGetName(NULL));
      xEventGroupSetBits(suspend_task_group, GENERAL_TASK_BIT);
      vTaskSuspend(NULL);
    }

    events();
    get_lls_data();
    get_rfid_data();
    check_dispatches();
    check_printer();
    check_reset();
    save_to_sd();

    vTaskDelay(100 / portTICK_PERIOD_MS);
  }
}

/// Una reconexión de Socket.IO pidió descargar las listas: los avisos de cambios de usuarios
/// o de precio que el servidor emitió mientras no había conexión se perdieron. Lo levanta
/// Websocket_Task y lo atiende HTTP_Task.
static volatile bool platform_sync_requested = false;

/**
 * @brief Se llama al restablecer la conexión con Socket.IO. Corre en Websocket_Task con
 *        http_mutex tomado, así que solo deja la descarga pedida para HTTP_Task.
 */
static void on_socketio_reconnected()
{
  platform_sync_requested = true;
}

/// La plataforma avisó (asignacionActualizada) que cambió una asignación o el límite de un
/// tag. Lo levanta Websocket_Task y lo atiende HTTP_Task con sync_limits().
static volatile bool limits_sync_requested = false;

/// La plataforma avisó (configuracionActualizada) que cambió la configuración del dispositivo,
/// como validarTag. Lo levanta Websocket_Task y lo atiende HTTP_Task con sync_device().
static volatile bool device_sync_requested = false;

/**
 * @brief Tarea encargada de la comunicación HTTP con el servidor.
 * @param pvParameters Parámetros de la tarea (no utilizados).
 */
void HTTP_Task(void *pvParameters)
{
  Global_Client_Builder http_builder;
  get_mac_address(WiFi.macAddress().c_str());
  
  size_t current_len = strlen(data_endpoint);
  size_t space_left = sizeof(data_endpoint) - current_len - 1; // -1 para el caracter nulo

  strncat(data_endpoint, device_name, space_left);
  data_endpoint[sizeof(data_endpoint) - 1] = '\0';

  logger.debugln(data_endpoint);

  http_client = (Ethernet_HTTP *)build_http_client(&http_builder);

  if(ca_cert[0] != '\0')
    http_client->set_certificate(ca_cert);

  unsigned long last_millis = 0;
  unsigned long last_link_check_millis = 0;
  unsigned long last_sync_millis = 0;
  unsigned long last_limits_sync_millis = 0;
  unsigned long sync_interval = 0;
  bool sync_attempted = false;
  bool sync_failed = false;

  while(true)
  {
    EventBits_t trigger_bit = xEventGroupGetBits(suspend_task_group);

    if(trigger_bit & TRIGGER_BIT)
    {
      logger.log("Suspendiendo tarea: ");
      logger.logln(pcTaskGetName(NULL));
      xEventGroupSetBits(suspend_task_group, HTTP_TASK_BIT);
      vTaskSuspend(NULL);
    }

    unsigned long current_millis = millis();

    // Antes que los eventos: si la plataforma rechaza la llave nueva, se vuelve a la anterior
    // y los eventos no se intentan con una llave que no sirve.
    check_new_api_key();
    check_events();
    check_updates();

    // Descarga de cliente, usuarios, tags y precio: en cuanto hay red después de
    // encender y luego cada 24 h. Si falla se reintenta cada 5 min; mientras
    // tanto se usan las listas guardadas en la SD. También al reconectar Socket.IO,
    // pero no antes de PLATFORM_SYNC_MIN_GAP_MS desde la anterior: se pospone, no se pierde.
    bool reconnect_sync = platform_sync_requested && current_millis - last_sync_millis >= PLATFORM_SYNC_MIN_GAP_MS;

    if(ethernet_begin && (!sync_attempted || reconnect_sync || current_millis - last_sync_millis >= sync_interval))
    {
      if(reconnect_sync)
        logger.logln("Se descargan las listas de la plataforma tras reconectar Socket.IO.");

      // Antes de descargar: si llega otra reconexión durante la descarga, se vuelve a pedir.
      platform_sync_requested = false;

      bool synced = sync_platform_data();

      sync_interval = synced ? PLATFORM_SYNC_INTERVAL_MS : PLATFORM_SYNC_RETRY_MS;
      last_sync_millis = millis();
      sync_attempted = true;

      // El fallo solo se registra la primera vez de la racha, no en cada reintento.
      if(synced)
        logger.logln("Datos de la plataforma actualizados; la siguiente descarga es en 24 h.");
      else if(!sync_failed)
        logger.logln("No se pudieron descargar los datos de la plataforma; se reintenta cada 5 min.");
      else
        logger.debugln("No se pudieron descargar los datos de la plataforma.");

      sync_failed = !synced;
      last_limits_sync_millis = last_sync_millis;
    }

    // Tags y asignaciones de litros: al avisar la plataforma y cada 30 min, porque la
    // plataforma no avisa al dar de alta o de baja un tag. Sin red se sigue despachando
    // con lo último descargado. Antes se consulta el dispositivo (validarTag), por si se
    // perdió el aviso configuracionActualizada.
    if(ethernet_begin && sync_attempted &&
       (limits_sync_requested || millis() - last_limits_sync_millis >= PLATFORM_LIMITS_SYNC_INTERVAL_MS))
    {
      if(limits_sync_requested)
        logger.logln("La plataforma aviso cambios en tags o asignaciones; se descargan.");

      limits_sync_requested = false;
      device_sync_requested = false;
      sync_device();
      sync_limits();
      last_limits_sync_millis = millis();
    }
    else if(ethernet_begin && sync_attempted && device_sync_requested)
    {
      // Antes de consultar: si llega otro aviso durante la consulta, se vuelve a pedir.
      device_sync_requested = false;
      logger.logln("La plataforma aviso cambios en la configuracion del equipo; se consulta.");
      sync_device();
    }

    // Enlace, IP del W5500 y renovación DHCP; después, si la plataforma dejó de responder con
    // el cable conectado, se reinicia el W5500 o el equipo. Antes era cada 60 s y solo se
    // revisaba el enlace: con el cable conectado nada recuperaba la red.
    if(current_millis - last_link_check_millis >= ETHERNET_CHECK_INTERVAL_MS)
    {
      xSemaphoreTake(http_mutex, portMAX_DELAY);
      check_ethernet_link();
      check_platform_reachability();
      xSemaphoreGive(http_mutex);

      last_link_check_millis = current_millis;
    }

    if(current_millis - last_millis > 60000)
    {
      send_last_events();

      last_millis = current_millis;
    }

    // Revisión diaria de firmware a las 04:00, una sola vez por día. La condición anterior
    // (hora 4, minuto 0) seguía cierta todo el minuto y este ciclo es de 100 ms: habría
    // consultado GitHub decenas de veces. Lo descargado se aplica con la pantalla en
    // reposo (check_firmware_triggers()).
    static uint8_t last_fw_check_day = 0xFF;

    if(ethernet_begin && rtc_data[RTC_HOUR_INDEX] == 4 && rtc_data[RTC_DAY_INDEX] != last_fw_check_day)
    {
      last_fw_check_day = rtc_data[RTC_DAY_INDEX];
      check_firmware_updates();
    }

    vTaskDelay(100 / portTICK_PERIOD_MS);
  }
}

/**
 * @brief Tarea encargada de la comunicación WebSocket/Socket.IO con el servidor.
 * @param pvParameters Parámetros de la tarea (no utilizados).
 */
void Websocket_Task(void *pvParameters)
{
  Global_Client_Builder websocket_builder;
  websocket_client = (Ethernet_SocketIO *)build_socketio_client(&websocket_builder);

  websocket_client->set_event(user_update_event, update_user);
  websocket_client->set_event(product_update_event, update_product);
  websocket_client->set_event(firmware_update_event, update_firmware);
  websocket_client->set_event(allocation_update_event, allocation_updated);
  websocket_client->set_event(api_key_event, api_key_updated);
  // Sexto evento: llena MAX_NUMBER_OF_EVENTS (Ethernet_SocketIO.h). Uno más se descarta.
  websocket_client->set_event(device_config_event, device_config_updated);
  websocket_client->set_reconnect_callback(on_socketio_reconnected);
  websocket_client->set_identifer(websocket_identifier, device_name);

  // La llave va junto al identificador al unirse al namespace. Se lee de api_key en cada
  // conexión: api_key_updated() la cambia en esta misma tarea y con http_mutex tomado.
  websocket_client->set_auth_key(websocket_api_key_field, api_key);
  websocket_client->set_namespace(socket_io_device_namespace);

  while(!ethernet_begin) { vTaskDelay(1000 / portTICK_PERIOD_MS); }

  // Si no se une al namespace (sin respuesta, o el servidor rechaza la llave), se cierra el
  // socket y handle_message() reintenta con espera.
  xSemaphoreTake(http_mutex, portMAX_DELAY);
  if(websocket_client->start_websocket_client())
    websocket_client->connect_namespaces();
  xSemaphoreGive(http_mutex);

  unsigned long last_reconnect_millis = 0;

  while(true)
  {
    EventBits_t trigger_bit = xEventGroupGetBits(suspend_task_group);

    if(trigger_bit & TRIGGER_BIT)
    {
      logger.log("Suspendiendo tarea: ");
      logger.logln(pcTaskGetName(NULL));
      xEventGroupSetBits(suspend_task_group, WS_TASK_BIT);
      vTaskSuspend(NULL);
    }

    if(!ethernet_begin)
    {
      unsigned long current_millis = millis();
      if(current_millis - last_reconnect_millis > 60000)
      {
        xSemaphoreTake(http_mutex, portMAX_DELAY);
        check_ethernet_link();
        xSemaphoreGive(http_mutex);
        last_reconnect_millis = current_millis;
      }
      vTaskDelay(1000 / portTICK_PERIOD_MS);
      continue;
    }

    xSemaphoreTake(http_mutex, portMAX_DELAY);
    websocket_client->handle_message();
    xSemaphoreGive(http_mutex);

    vTaskDelay(100 / portTICK_PERIOD_MS);
  }
}

/**
 * @brief Tarea encargada de gestionar la pantalla y la interacción con el teclado.
 * @param pvParameters Parámetros de la tarea (no utilizados).
 */
void Screen_Task(void *pvParameters)
{
  xSemaphoreTake(screen_mutex, portMAX_DELAY);
  Screen_Builder screen_builder;
  Printer_Builder printer_builder;

  screen = (Screen *)build_screen_device(&screen_builder);
  printer = (Printer *)build_peripehals_device(&printer_builder);

  // Versión del ESP32 para el renglón de avisos del login. Se arma aquí y no en
  // config_github(): setup() corre antes de crear la pantalla y con screen nulo el equipo
  // se reiniciaba en cada arranque (1.2.7). La versión ya se leyó de /github.txt en setup().
  if(current_esp32_fw_v[0] != '\0')
  {
    char version_text[DISPLAY_WRONG_PASS_TEXT_LENGTH + 1];
    snprintf(version_text, sizeof(version_text), "Version %s", current_esp32_fw_v);
    screen->set_version_text(version_text);
  }

  const int rows = 4;
  const int cols = 4;

  char keys[rows][cols]
  {
    {   '1', '2' ,'3',     UP  },
    {   '4', '5' ,'6',    DOWN },
    {   '7', '8' ,'9',   CLEAR },
    { LOCK , '0' , BACK, ENTER }
  };

  uint8_t row_pins[rows] = {7, 6, 5, 4};
  uint8_t col_pins[cols] = {0, 1, 2, 3};

  Keypad_I2C keypad = Keypad_I2C(makeKeymap(keys), row_pins, col_pins, rows, cols, KEYPAD_ADDR);
  keypad.begin();

  for(int i = 0; i < 14; i++)
    screen->set_sate_callback(state_callback_functions[i], (screen_state)i);

  screen->init(brightness);
  screen->set_price(price);
  screen->set_product((const char *)product);
  screen->set_tag_validation(tag_validation_enabled);

  update_display_rtc();

  last_rtc_day = rtc_data[RTC_DAY_INDEX];

  xSemaphoreGive(screen_mutex);

  rtc_ready = true;

  while(true)
  {
    char key = keypad.getKey();

    static unsigned long last_rtc_update = 0;
    unsigned long now = millis();
    if(now - last_rtc_update >= 500)
    {
      // Con RTC propio solo se refresca rtc_data (tickets, JSON, logs) y la hora
      // la pinta la pantalla desde su reloj interno: escribirle en cada ciclo
      // competía con ese RTC y causaba parpadeo. Sin RTC propio es al revés,
      // el MCU es el único que puede repintar la hora en cada ciclo.
      update_display_rtc(!DISPLAY_HAS_INTERNAL_RTC);

      // Resincronización puntual una vez al día: solo aplica cuando la pantalla
      // mantiene la hora por sí misma, para corregir la deriva contra el DS3231.
      if constexpr (DISPLAY_HAS_INTERNAL_RTC)
      {
        if(last_display_rtc_sync_day != rtc_data[RTC_DAY_INDEX])
          sync_display_rtc();
      }

      last_rtc_update = now;
    }

    // La validación del tag la cambia HTTP_Task; solo esta tarea toca la pantalla. Aplica
    // desde el siguiente "iniciar": el despacho en curso conserva la suya.
    screen->set_tag_validation(tag_validation_enabled);

    manage_screen(key);

    // Los relés se aplican aquí y no en General_Task: esa tarea lee el tag (al iniciar y
    // al reanudar) y otros periféricos, y cada lectura del lector RFID la bloquea de 100 a
    // 200 ms, lo que retrasaría el corte al llegar a la cantidad.
    read_write_ios();

    update_calibration_console();
    serial_commands();

    if(pending_print)
    {
      pending_print = false;
      execute_print_ticket();
    }

    vTaskDelay(10 / portTICK_PERIOD_MS);
  }
}

/**
 * @brief Función de configuración inicial de Arduino. Inicializa hardware, parámetros y tareas.
 */
void setup()
{
  // En release el log va a la SD y nadie abre el puerto serie: se abre para la consola
  // de calibración, que solo escribe en la pantalla de calibración. En depuración ya lo
  // abre el logger.
  #ifndef debug_mode
    Serial.begin(115200);
  #endif

  config_io_pins();
  // La página del flasheo de los ATmega mide 131 bytes y el buffer de Wire es de 128 por
  // defecto: sin esto se perdían los últimos 3 bytes de cada página.
  Wire.setBufferSize(256);
  Wire.begin(SDA_PIN, SCL_PIN);
  SPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI);

  vTaskDelay(1000 / portTICK_PERIOD_MS);

  update_display_rtc(false);
  config_logger();
  config_parameters();
  config_afterflow();
  sync_ticket_number();
  config_users();
  config_tag_validation();
  config_tags();
  config_allocations();
  read_api_key();
  read_ca_cert();
  config_github();

  const esp_partition_t *running = esp_ota_get_running_partition();
  logger.log("Particion en uso: ");
  logger.logln(running != nullptr ? running->label : "?");

  // Al encender, la memoria RTC trae basura: el contador solo vale tras un ESP.restart().
  if(network_restart_magic != NETWORK_RESTART_MAGIC || esp_reset_reason() == ESP_RST_POWERON)
  {
    network_restart_magic = NETWORK_RESTART_MAGIC;
    network_restart_count = 0;
  }
  else if(network_restart_count > 0)
  {
    logger.log("Reinicios seguidos por falta de respuesta de la plataforma: ");
    logger.logln((unsigned int)network_restart_count);
  }

  // Un solo renglón con todas las direcciones que responden.
  logger.log("Dispositivos I2C:");

  for(int i = 0; i < 128; i++)
  {
    // Las apps del display y de la impresora procesan una escritura vacía como un comando
    // (con lo que quede en su buffer; 0x00 es el reinicio por watchdog): no se sondean.
    if(i == DISPLAY_ADDR || i == PRINTER_ADDR)
      continue;

    Wire.beginTransmission(i);

    if(Wire.endTransmission() == 0)
    {
      logger.log(" 0x");

      if(i < 0x10)
        logger.log("0");

      logger.log(i, HEX);
    }
  }

  logger.logln();

  config_ethernet();



  read_core_dump();
  config_tasks();

  vTaskDelete(NULL);
}

/**
 * @brief Bucle principal de Arduino. La lógica se ejecuta en las tareas de FreeRTOS.
 */
void loop()
{
  vTaskDelay(10 / portTICK_PERIOD_MS);
}

/**
 * @brief Estado inicial del sistema.
 * 
 * Esta función se encarga de configurar el estado inicial del sistema, incluyendo
 * la limpieza de la contraseña ingresada y la configuración del usuario por defecto.
 * 
 * @param p_info  Puntero a la información del estado.
 * @param args    Argumentos adicionales.
 */
void initial(uint8_t *p_info, int args)
{
  active_user = nullptr;
  active_password = nullptr;
}

/**
 * @brief Verifica la contraseña ingresada por el usuario.
 * 
 * Compara la contraseña ingresada con las contraseñas almacenadas en los parámetros
 * del sistema. Si la contraseña es correcta, se cambia el estado de la pantalla al menú
 * correspondiente. Si es incorrecta, se muestra un mensaje de error en la pantalla.
 * 
 * @param p_password  Puntero a la contraseña ingresada.
 * @param args        Argumentos adicionales.
 */
void check_password(uint8_t *p_password, int args)
{
  bool correct_password = false;

  // Aquí no hay sesión abierta: es el momento seguro para usar la última lista.
  apply_pending_users();

  for(int i = 0; i < number_of_users; i++)
  {
    if(strcmp((const char *)p_password, passwords[i]) == 0)
    {
      screen_state next_state = screen->get_calibration_pin_state() ? MENU_CAL_SCREEN_STATE : MENU_SCREEN_STATE;
      screen->set_transition(true, next_state);
      correct_password = true;

      active_user = user_names[i];
      active_password = passwords[i];

      user_index = i;
      
      trigger_event(LOG_IN, true);

      logger.log("Inicio de sesion: ");
      logger.logln(active_user);
    }
  }

  if(!correct_password)
  {
    const char *text = "Clave invalida";
    logger.logln(text);

    // Rellenado con espacios para borrar completa la versión que el login muestra en el renglón.
    char field[DISPLAY_WRONG_PASS_TEXT_LENGTH];
    memset(field, ' ', sizeof(field));
    memcpy(field, text, strlen(text));
    screen->write_to_address(DISPLAY_WRONG_PASS_ADDRESS, (uint8_t *)field, sizeof(field));
  }
}

/**
 * @brief Imprime el ticket de despacho.
 * 
 * Esta función se encarga de imprimir el ticket del día o el correspondiente al último despacho
 * realizado. Si no hay despachos registrados, se muestra un mensaje indicando que no
 * se han realizado despachos.
 * 
 * @param p_data Puntero a los datos del ticket.
 * @param args   Argumentos adicionales que determinan el tipo de impresión.
 *               0: Imprimir último ticket (datos en p_data).
 *               1: Imprimir último ticket (obtener datos del sistema).
 *               2: Imprimir ticket del día (obtener todos los despachos del día).
 */
void print_ticket(uint8_t *p_data, int args)
{
  if(args == 0 && p_data)
  {
    strncpy(pending_print_data, (const char *)p_data, sizeof(pending_print_data) - 1);
    pending_print_data[sizeof(pending_print_data) - 1] = '\0';
  }

  pending_print_args = args;
  pending_print = true;
}

void execute_print_ticket()
{
  logger.debug("printer_connected: ");
  logger.debugln(printer_connected);

  if(printer_connected == 0)
  {
    logger.logln("Impresora no conectada, omitiendo impresion.");
    return;
  }

  int args = pending_print_args;

  if(args == 0 || args == 1)
  {
    char last_dispatch[128] = "";

    bool print_continue = true;
    if(args == 0)
      strncpy(last_dispatch, pending_print_data, sizeof(last_dispatch));
    else if(args == 1)
      print_continue = get_last_dispatch(last_dispatch);

    last_dispatch[sizeof(last_dispatch) - 1] = '\0';

    if(print_continue == 1)
    {
      logger.logln("Imprimiendo ultimo ticket...");

      ticket_struct ticket;
      uint8_t rtc_array[7];
      logger.debugln(last_dispatch);

      build_ticket(&ticket, last_dispatch, rtc_array);

      printing = true;
      printer->print_last_ticket(&ticket);
      printing = false;
    }
    else if(print_continue == 0)
      logger.logln("No se han realizado despachos");
    else if(print_continue < 0)
      return;
  }
  else if(args == 2)
  {
    int lines = get_number_of_lines(DISPATCHES_PATH);
    logger.debugln(lines);

    if(lines < 0)
    {
      logger.logln("No se pudieron leer los despachos.");
      return;
    }

    // dispatches[] y tickets[] tienen MAX_NUMBER_OF_DISPATCHES renglones.
    if(lines > MAX_NUMBER_OF_DISPATCHES)
    {
      logger.logln("Hay mas despachos de los que caben en el ticket del dia; se imprimen los primeros.");
      lines = MAX_NUMBER_OF_DISPATCHES;
    }

    logger.logln("Imprimiendo ticket del dia...");

    if(lines > 0)
    {
      // Prefijo "año;mes;día;" del registro, igual que en check_dispatches().
      char date[16];
      snprintf(date, sizeof(date), "%u;%u;%u;", rtc_data[RTC_YEAR_INDEX], rtc_data[RTC_MONTH_INDEX], rtc_data[RTC_DAY_INDEX]);
      size_t date_length = strlen(date);

      if(!get_dispatches(dispatches, lines))
      {
        logger.logln("No se pudieron leer los despachos.");
        return;
      }

      size_t counter = 0;
      for(int i = 0; i < lines; i++)
      {
        if(strncmp(dispatches[i], date, date_length) == 0)
          counter++;
      }

      if(counter > 0)
      {
        int ticket_counter = 0;

        // build_ticket() escribe en este arreglo la fecha y hora de cada despacho.
        // Con rtc_data pisaba el reloj que usan los eventos mientras se imprimía.
        uint8_t dispatch_rtc[7];

        for(int i = 0; i < lines; i++)
        {
          if(strncmp(dispatches[i], date, date_length) == 0)
            build_ticket(&tickets[ticket_counter++], dispatches[i], dispatch_rtc);
        }

        printing = true;
        printer->print_day_ticket(tickets, counter);
        printing = false;
      }
      else
        logger.logln("No se han hecho despachos este día.");
    }
  }
}

/**
 * @brief Función de calibración del caudalímetro.
 * 
 * Esta función permite calibrar el caudalímetro del sistema mediante el volúmen
 * de combustible medido.
 * 
 * @param p_calibration_data  Puntero a los datos de calibración.
 * @param args                Acción a realizar:
 *                            0: Abrir las válvulas (enciende los relés) para llenar el patrón.
 *                            1: Leer el volumen medido (pulsos × factor K × offset, igual que
 *                               el despacho).
 *                            2: Esperar a que termine el escurrimiento, calcular el factor K
 *                               con el volumen patrón recibido y guardarlo en la SD. Con
 *                               patrón 0 solo cancela.
 *                            3: Cerrar las válvulas (detener).
 */
void calibrate(uint8_t *p_calibration_data, int args)
{
  float *volume = (float *)p_calibration_data;

  switch(args)
  {
    case 0:
    {
      uint8_t current_relay_states[3] = { RELAY_ON, RELAY_ON, RELAY_ON };
      xQueueSend(Relay_Queue, (void *)&current_relay_states[0], pdMS_TO_TICKS(10));
      calibration_report("Calibracion: valvulas abiertas.");
      break;
    }

    case 1:
    {
      // Misma fórmula que el despacho: la pantalla de calibración marca lo mismo que
      // marcaría un despacho con esos pulsos.
      *volume = flow_counter * k_factor * offset;
      break;
    }

    case 2:
    {
      uint8_t current_relay_states[3] = { RELAY_OFF, RELAY_OFF, RELAY_OFF };
      xQueueSend(Relay_Queue, (void *)&current_relay_states[0], pdMS_TO_TICKS(10));

      // El escurrimiento empezó a contarse al detener. El patrón incluye lo que salió
      // después de cerrar, así que los pulsos también deben incluirlo.
      wait_afterflow();

      // Los pulsos de la calibración no son de ningún despacho, así que se descartan
      // también al cancelar (patrón en 0): antes se quedaban en el contador y el
      // siguiente despacho arrancaba con esos litros. Quedan como último vertido para
      // el comando "ajuste" de la consola.
      uint64_t pulses = flow_counter;
      flow_counter = 0;
      last_pour_pulses = pulses;
      last_pour_ticket = 0;

      if(*volume <= 0.0f)
      {
        calibration_report("Calibracion cancelada: no se capturo el volumen patron.");
        return;
      }

      // Sin pulsos el factor K saldría infinito y se guardaría en la SD: todos los
      // despachos marcarían NaN y el despacho por cantidad ya no se detendría solo.
      if(pulses == 0)
      {
        calibration_report("Calibracion cancelada: el caudalimetro no registro pulsos.");
        return;
      }

      // Con el offset, para que pulsos × K × offset dé exactamente el patrón.
      float old_k_factor = k_factor;
      k_factor = (*volume) / ((float)pulses * offset);

      char text[128];
      snprintf(text, sizeof(text), "Calibracion: patron %.2f L, %u pulsos. K %.6f -> %.6f (%+.2f %%)",
               *volume, (unsigned)pulses, old_k_factor, k_factor, (k_factor / old_k_factor - 1.0f) * 100.0f);
      calibration_report(text);

      save_factor(k_factor, K_FACTOR_POS);
      break;
    }

    case 3:
    {
      uint8_t current_relay_states[3] = { RELAY_OFF, RELAY_OFF, RELAY_OFF };
      xQueueSend(Relay_Queue, (void *)&current_relay_states[0], pdMS_TO_TICKS(10));

      // La pantalla también pasa por aquí al confirmar o al salir; solo se reporta
      // cuando de verdad se cierran las válvulas.
      if(calibrating)
      {
        char text[96];
        snprintf(text, sizeof(text), "Calibracion detenida: %u pulsos = %.2f L. Midiendo escurrimiento...",
                 (unsigned)flow_counter, flow_counter * k_factor * offset);
        calibration_report(text);

        // La pantalla deja de actualizarse al detener: se le pasan los pulsos que llegaron
        // desde su última lectura, y al terminar el escurrimiento, el total.
        show_calibration_total();
      }
      break;
    }
  }
}

/**
 * @brief Despacha combustible y genera el ticket correspondiente.
 * 
 * Esta función se encarga de realizar el despacho de combustible, ya sea solo leyendo
 * el volumen despachado o realizando todo el proceso de despacho y generación de ticket.
 * 
 * @param p_dispatch_volume Puntero al volumen despachado.
 * @param args              Acción a realizar:
 *                          0: Iniciar despacho (enciende los relés) y leer el volumen inicial.
 *                          1: Leer el volumen despachado.
 *                          2: Detener el despacho (apaga los relés).
 *                          3: Finalizar el despacho: corta los relés, espera a que termine el
 *                             escurrimiento y toma la lectura final; incrementa el folio, genera
 *                             el evento, guarda en SD, imprime el ticket, persiste el folio y
 *                             reinicia el contador de pulsos.
 */
void dispatch(uint8_t *p_dispatch_volume, int args)
{
  switch(args)
  {
    case 0:
    {
      uint8_t current_relay_states[3] = { RELAY_ON, RELAY_ON, RELAY_ON };
      if(xQueueSend(Relay_Queue, (void *)&current_relay_states[0], pdMS_TO_TICKS(10)) == pdTRUE)
      {
        logger.logln("Despacho inicializado");
        float *dispatched_volume = (float *)p_dispatch_volume;
        *dispatched_volume = flow_counter * k_factor * offset;
      }
      break;
    }

    case 1:
    {
      float *dispatched_volume = (float *)p_dispatch_volume;
      *dispatched_volume = flow_counter * k_factor * offset;
      break;
    }

    case 2:
    {
      uint8_t current_relay_states[3] = { RELAY_OFF, RELAY_OFF, RELAY_OFF };
      if(xQueueSend(Relay_Queue, (void *)&current_relay_states[0], pdMS_TO_TICKS(10)) == pdTRUE)
          logger.logln("Despacho detenido");
      break;
    }

    case 3:
    {
      // Corte inmediato: al llegar a la cantidad, el despacho termina aquí con las válvulas
      // abiertas, y la cola de relés no se aplicaría hasta después de la espera.
      // Antes se vacía la cola: si se reanudó ya en la cantidad (el escurrimiento de la
      // pausa la alcanzó), el encendido de run_dispatch() sigue pendiente, y
      // read_write_ios() lo aplicaría después de este corte. Los relés quedaban encendidos
      // con el despacho terminado, y la ISR ya no contaba lo que saliera.
      xQueueReset(Relay_Queue);
      uint8_t current_relay_states[3] = { RELAY_OFF, RELAY_OFF, RELAY_OFF };
      relay_control(current_relay_states);
      logger.logln("Despacho detenido");

      if(dispatching)
        begin_afterflow();

      dispatching = false;

      // El ticket espera a que el medidor deje de dar pulsos: así incluye lo que salió
      // después de cerrar las válvulas, en esta y en cada pausa del despacho.
      wait_afterflow();

      uint64_t pulses = flow_counter;
      float *dispatched_volume = (float *)p_dispatch_volume;
      float liters = pulses * k_factor * offset;
      *dispatched_volume = liters;

      // Litros e importe finales en la pantalla, los mismos del ticket.
      uint32_t int_dispatched_liters = (uint32_t)(liters * 100);
      uint32_t int_dispatched_cost = (uint32_t)(liters * price * 100);
      screen->write_to_address(DISPLAY_DISPATCHED_VOLUME_ADDRESS, (uint8_t *)&int_dispatched_liters, sizeof(uint32_t), true);
      screen->write_to_address(DISPLAY_DISPATCHED_COST_ADDRESS, (uint8_t *)&int_dispatched_cost, sizeof(uint32_t), true);

      ticket_number++;

      last_pour_pulses = pulses;
      last_pour_ticket = ticket_number;

      // Con la validación, el despacho solo arranca con un tag registrado, así que el
      // evento siempre lleva su tag, aunque el tag ya no esté frente al lector. Sin ella
      // va con "tag": null y sin asignación: str_tag conserva el tag del último despacho
      // validado y no se le debe atribuir este. Cuenta la regla con la que arrancó este
      // despacho, aunque la plataforma la haya cambiado después.
      bool tag_required = screen->dispatch_requires_tag();
      uint32_t allocation_id = tag_required ? screen->get_tag_allocation_id() : 0;
      trigger_event(FUEL_DISPATCHED, true, liters, tag_required, allocation_id);

      // Se descuenta del saldo en cuanto termina, con o sin red, con los mismos litros
      // del evento (incluido el excedente del cierre); se libera cuando la plataforma
      // confirma el evento (confirm_consumption()).
      if(allocation_id > 0)
        add_pending_consumption(allocation_id, (int32_t)(uint32_t)(liters * 100));
      char str_dispatch[160];
      build_dispatch_string(str_dispatch, liters);

      build_sd_info(DISPATCHES_PATH, str_dispatch, SAVE_DISPATCH);

      print_ticket((uint8_t *)str_dispatch, 0);
  
      char str_ticket_number[10];
      snprintf(str_ticket_number, sizeof(str_ticket_number), "%u", ticket_number);
      str_ticket_number[sizeof(str_ticket_number) - 1] = '\0';
      build_sd_info(PARAMETERS_PATH, str_ticket_number, SAVE_GENERAL_PARAMETER, TICKET_NUMBER_POS);

      flow_counter = 0;
      break;
    }
  }
}

/**
 * @brief Actualiza la información del RTC en el sistema.
 * 
 * Esta función se encarga de leer los datos del RTC y actualizar la hora, fecha y
 * demás parámetros en el sistema.
 * 
 * @param p_rtc_info  Puntero a la información del RTC.
 * @param args        Argumentos adicionales.
 */
void rtc_info(uint8_t *p_rtc_info, int args)
{
  rtc.setSecond(0);
  rtc.setHour(p_rtc_info[0] & 0xFF);
  rtc.setMinute(p_rtc_info[1] & 0xFF);
  rtc.setDate(p_rtc_info[2] & 0xFF);
  rtc.setMonth(p_rtc_info[3] & 0xFF);
  rtc.setYear(p_rtc_info[4] & 0xFF);

  update_display_rtc();
}

/**
 * @brief Actualiza el precio del producto en el sistema.
 * 
 * Esta función permite modificar el precio del producto actual y guarda el cambio
 * en los parámetros del sistema.
 * 
 * @param p_price_info  Puntero a la información del precio.
 * @param args          Argumentos adicionales.
 */
void price_info(uint8_t *p_price_info, int args)
{
  if(args == 1)
  {
    float new_price = *(float *)p_price_info;
    price = new_price;
    char price_str[10];

    // "%.2f" redondea al centavo. Antes se separaba entero y decimales con "%u.%u":
    // al truncar el float se perdía un centavo (23.57 -> "23.56") y faltaba el cero
    // a la izquierda (23.05 -> "23.4", que se lee como 23.40). Este texto va a la SD
    // y al servidor, así que tras reiniciar la bomba cobraba el precio equivocado.
    snprintf(price_str, sizeof(price_str), "%.2f", new_price);
    price_str[sizeof(price_str) - 1] = '\0';

    build_sd_info(PARAMETERS_PATH, price_str, SAVE_GENERAL_PARAMETER, PRICE_POS);

    trigger_update(PRICE_UPDATE, price_str, product, product_id);
  }
}

/**
 * @brief Muestra la información del ticket en la pantalla.
 * 
 * Esta función se encarga de mostrar en la pantalla los datos relevantes del ticket,
 * como el nombre del negocio, dirección, RFC, entre otros.
 * 
 * @param p_business_info Puntero a la información del negocio.
 * @param args            Argumentos adicionales.
 */
void show_ticket_info(uint8_t *p_business_info, int args)
{
  if(args == 1)
  {
    for(int i = 0; i < 6; i++)
    {
      display_status = screen->write_to_address(display_ticket_info_addresses[i], (uint8_t *)display_ticket_info[i], strlen(display_ticket_info[i]));
      logger.debug(i + 1);
      logger.debug(". ");
      logger.debugln(display_ticket_info[i]);
      vTaskDelay(20 / portTICK_PERIOD_MS);
    }
  }
  else if(args == 2)
  {
    const char *text = "                                       ";
    for(int i = 0; i < 6; i++)
    {
      display_status = screen->write_to_address(display_ticket_info_addresses[i], (uint8_t *)text, strlen(text));
      vTaskDelay(20 / portTICK_PERIOD_MS);
    }
  }
}

/**
 * @brief Actualiza el brillo de la pantalla.
 * 
 * Esta función permite modificar el brillo de la pantalla y guarda el cambio en los
 * parámetros del sistema.
 * 
 * @param p_brightness  Puntero al valor de brillo.
 * @param args          Argumentos adicionales.
 */
void brightness_info(uint8_t *p_brightness, int args)
{
  brightness = *p_brightness;

  display_status = screen->set_brightness(brightness, true);

  char brightness_str[5];
  snprintf(brightness_str, sizeof(brightness_str), "%u\0", brightness);

  brightness_str[sizeof(brightness_str) - 1] = '\0';

  build_sd_info(PARAMETERS_PATH, brightness_str, SAVE_GENERAL_PARAMETER, BRIGHTNESS_POS);
}

/**
 * @brief Obtiene la dirección MAC del dispositivo.
 * 
 * Esta función se encarga de leer y almacenar la dirección MAC del dispositivo en
 * el formato adecuado para su uso en el sistema.
 * 
 * @param p_mac_address Puntero a la dirección MAC en formato de texto.
 */
void get_mac_address(const char *p_mac_address)
{
  char *ptr = &mac_address[0];
  do
  {
    if(*p_mac_address != ':')
      *ptr++ = *p_mac_address;
  } 
  while (*p_mac_address++);

  *ptr = '\0';

  logger.log("MAC: ");
  logger.logln(mac_address);
}

/**
 * @brief Maneja la transición entre estados de la pantalla.
 * 
 * Esta función se encarga de gestionar el cambio de estados en la pantalla principal,
 * así como de reiniciar el temporizador de inactividad si se ha presionado una tecla.
 * 
 * @param p_key Carácter de la tecla presionada.
 */
void manage_screen(char p_key)
{
  unsigned long current_millis = millis();
  static unsigned long last_millis = 0;
  static uint8_t lock_dim_level = 0;
  static bool busy_dimmed = false;

  screen_state current_screen_state = screen->get_screen_state();
  bool in_lock = (current_screen_state == INITIAL_SCREEN_STATE);
  bool in_busy = (current_screen_state == DISPATCH_SCREEN_STATE
                  || current_screen_state == CALIBRATION_SCREEN_STATE);

  if(p_key)
  {
    last_millis = current_millis;

    if(in_lock && lock_dim_level != 0)
    {
      screen->set_brightness(screen->get_brightness(), false);
      lock_dim_level = 0;
    }

    if(in_busy && busy_dimmed)
    {
      screen->set_brightness(screen->get_brightness(), false);
      busy_dimmed = false;
    }
  }

  if(!in_lock
     && current_screen_state != DISPATCH_SCREEN_STATE
     && current_screen_state != CALIBRATION_SCREEN_STATE
     && current_millis - last_millis > 300000UL)
  {
    screen->set_transition(true, INITIAL_SCREEN_STATE);
    last_millis = current_millis;
    lock_dim_level = 0;
  }

  if(in_lock)
  {
    unsigned long lock_elapsed = current_millis - last_millis;

    if(lock_dim_level == 0 && lock_elapsed > 60000UL)
    {
      screen->set_brightness(10, false);
      lock_dim_level = 1;
    }
    else if(lock_dim_level == 1 && lock_elapsed > 300000UL)
    {
      screen->set_brightness(0, false);
      lock_dim_level = 2;
    }
  }
  else if(lock_dim_level != 0)
  {
    screen->set_brightness(screen->get_brightness(), false);
    lock_dim_level = 0;
  }

  if(in_busy)
  {
    if(!busy_dimmed
       && current_millis - last_millis > 120000UL
       && screen->get_brightness() > 20)
    {
      screen->set_brightness(20, false);
      busy_dimmed = true;
    }
  }
  else if(busy_dimmed)
  {
    screen->set_brightness(screen->get_brightness(), false);
    busy_dimmed = false;
  }

  printer_status = printer->read_peripehal_data(&voltage, &sat_out, &printer_connected);

  if(current_screen_state == INITIAL_SCREEN_STATE)
    check_firmware_triggers();

  // El cambio de pagina se envia ANTES de la telemetria: change_pic es un
  // comando de una sola oportunidad (Screen::update limpia m_pic_changed al
  // enviarlo) mientras que los valores de show_variables son idempotentes y se
  // reescriben cada 500 ms. Si la cola del ATmega llegara a llenarse, conviene
  // que lo que se pierda sea un valor repetible y no el cambio de pantalla.
  display_status = screen->update(p_key);

  static unsigned long last_variables_update = 0;
  unsigned long vars_now = millis();
  if(vars_now - last_variables_update >= 500)
  {
    show_variables();
    last_variables_update = vars_now;
  }

  /* if(printer_status != Printer::NO_DEVICE_ERROR)
    printer->start_device();

  if(display_status != Screen::NO_DEVICE_ERROR)
    screen->start_device(); */
}

/**
 * @brief Muestra el voltaje de la batería en la pantalla.
 * 
 * Esta función se encarga de mostrar el voltaje actual de la batería en la dirección
 * de memoria correspondiente en la pantalla.
 * 
 * @param p_voltage Voltaje a mostrar.
 */
void show_variables()
{
  int16_t int_voltage = (int16_t)(voltage * 10);
  int16_t fuel_temp = (int16_t)lls_temp;
  int16_t fuel_level = map(lls_fuel_level, 0, max_fuel_level, 0, 100);

  screen->write_to_address(DISPLAY_VOLTAGE_VALUE_ADDRESS, (uint8_t *)&int_voltage, sizeof(int_voltage), true);
  screen->write_to_address(DISPLAY_FUEL_TEMP_ADDRESS, (uint8_t *)&fuel_temp, sizeof(fuel_temp), true);
  screen->write_to_address(DISPLAY_FUEL_LEVEL_ADDRESS, (uint8_t *)&fuel_level, sizeof(fuel_level), true);
}

/**
 * @brief Actualiza la información del RTC en la pantalla.
 * 
 * Esta función lee los datos del RTC y los muestra en la pantalla en el formato
 * correspondiente.
 * 
 * @param p_display_write Indica si se debe escribir en la pantalla.
 */
void update_display_rtc(bool p_display_write)
{
  bool century = false;
  bool h12 = false;
  bool pm = false;
  
  rtc_data[RTC_YEAR_INDEX] = rtc.getYear();
  rtc_data[RTC_MONTH_INDEX] = rtc.getMonth(century);
  rtc_data[RTC_DAY_INDEX] = rtc.getDate();
  rtc_data[RTC_HOUR_INDEX] = rtc.getHour(h12, pm);
  rtc_data[RTC_MINUTE_INDEX] = rtc.getMinute();
  rtc_data[RTC_SECOND_INDEX] = rtc.getSecond();

  if(p_display_write)
    sync_display_rtc();
}

/**
 * @brief Sincroniza el RTC interno de la pantalla con el RTC del sistema.
 *
 * El registro y la cadencia dependen de DISPLAY_HAS_INTERNAL_RTC (ver main.h):
 *
 * - Pantalla CON RTC propio (envs esp32*): escribe en RTC_Set (0x009C), que
 *   ajusta el RTC de hardware una sola vez. A partir de ahí la pantalla mantiene
 *   la hora por sí misma (supercapacitor) y el control "Text RTC" de DGUS la
 *   pinta sin intervención del MCU, así que esta es una operación PUNTUAL:
 *   arranque, cambio manual de hora y una resincronización diaria. Escribirle
 *   cada 500 ms en 0x0010, como se hacía antes, competía con el RTC de hardware
 *   (el núcleo de la GUI reescribe ese registro en cada refresco) y era la
 *   causa del parpadeo entre la hora enviada y la del RTC interno.
 *
 * - Pantalla SIN RTC (envs esp32*_legacy): escribe en 0x0010, el único registro
 *   que acepta escritura en ese hardware. Ahí no hay con quien competir, pero
 *   tampoco hay reloj que avance solo, de modo que el bucle de 500 ms la llama
 *   en cada ciclo para repintar la hora.
 *
 * En ambos casos los valores van en BINARIO (no BCD): año 2026 -> 0x1A.
 */
void sync_display_rtc()
{
  if constexpr (DISPLAY_HAS_INTERNAL_RTC)
  {
    // RTC_Set (0x009C), 4 words: 0x5AA5 + año, mes, día, hora, minuto y segundo,
    // sin byte de día de la semana porque DGUS lo calcula.
    // Trama: 5A A5 0B 82 00 9C 5A A5 AA MM DD hh mm ss
    uint8_t rtc_set[] =
    {
      (uint8_t)(ENABLE_RTC_SET_CMD >> 8), (uint8_t)(ENABLE_RTC_SET_CMD & 0xFF),
      rtc_data[RTC_YEAR_INDEX], rtc_data[RTC_MONTH_INDEX], rtc_data[RTC_DAY_INDEX],
      rtc_data[RTC_HOUR_INDEX], rtc_data[RTC_MINUTE_INDEX], rtc_data[RTC_SECOND_INDEX]
    };

    display_status = screen->write_to_address(DISPLAY_RTC_SET_ADDRESS, rtc_set, sizeof(rtc_set));
  }
  else
  {
    // Registro 0x0010, 4 words: año, mes, día, semana, hora, minuto, segundo y
    // un byte sin usar. rtc_data ya tiene ese orden (índice 3 = semana, se queda
    // en 0 y DGUS la calcula); solo falta el relleno D0 para cerrar las 4 words.
    // Trama: 5A A5 0B 82 00 10 AA MM DD 00 hh mm ss 00
    uint8_t rtc_now[8] = { 0 };

    memcpy(rtc_now, rtc_data, sizeof(rtc_data));

    display_status = screen->write_to_address(DISPLAY_RTC_ADDRESS, rtc_now, sizeof(rtc_now));
  }

  last_display_rtc_sync_day = rtc_data[RTC_DAY_INDEX];
}

/**
 * @brief Configura los parámetros del sistema desde la tarjeta SD.
 * 
 * Esta función se encarga de leer los parámetros almacenados en la tarjeta SD y
 * configurarlos en el sistema. Si no se pueden leer los parámetros, se configuran
 * valores por defecto.
 */
void config_parameters()
{
  int lines = count_lines(PARAMETERS_PATH);

  // Solo se restaura el respaldo si al archivo le faltan renglones: no existe, o un corte
  // de luz lo dejó a medias al reescribirlo. Antes se restauraba siempre que no tuviera
  // exactamente 21 saltos de línea: con un renglón vacío de más, o sin el salto final,
  // cada arranque tiraba lo guardado (factor K, precio, folio...). A medianoche el
  // respaldo se copia del principal, así que heredaba el mismo defecto y nunca se salía.
  if(lines < PARAMETERS_LINES)
  {
    if(count_lines(PARAMETERS_BACKUP_PATH) >= PARAMETERS_LINES)
    {
      copy_backup(PARAMETERS_PATH, PARAMETERS_BACKUP_PATH);
      lines = count_lines(PARAMETERS_PATH);
      snprintf(parameters_note, sizeof(parameters_note), "/Parametros.txt estaba incompleto: se restauro del respaldo.");
    }
    else
      snprintf(parameters_note, sizeof(parameters_note), "/Parametros.txt tiene %d renglones de %d y el respaldo no sirve.",
               lines < 0 ? 0 : lines, PARAMETERS_LINES);
  }

  // read_file() no revisa el tamaño del buffer: no se leen más renglones de los que caben.
  if(lines > PARAMETERS_LINES)
    lines = PARAMETERS_LINES;

  char sd_parameters[PARAMETERS_LINES][128] = {};
  int read = lines > 0 ? read_file(PARAMETERS_PATH, sd_parameters, lines, '\n') : 0;

  // Si sobran renglones o al último le falta el salto de línea, se reescribe con los 21
  // para que los guardados y el siguiente arranque lo encuentren completo.
  if(read == PARAMETERS_LINES && get_number_of_lines(PARAMETERS_PATH) != PARAMETERS_LINES)
  {
    if(write_lines(PARAMETERS_PATH, sd_parameters, PARAMETERS_LINES))
      snprintf(parameters_note, sizeof(parameters_note), "/Parametros.txt no tenia 21 renglones exactos: se corrigio.");
  }

  if(parameters_note[0] != '\0')
    logger.logln(parameters_note);

  if(read > 0)
  {
    // Si el archivo quedó incompleto, los renglones que faltan conservan su valor por defecto.
    auto has = [read](int p_position) { return p_position < read; };

    for(int i = 0; i < 10 && has(i); i++)
    {
      memset(parameters[i], '\0', parameters_sizes[i]);
      strncpy((char *)parameters[i], (const char *)sd_parameters[i], parameters_sizes[i] - 1);
      parameters[i][parameters_sizes[i] - 1] = '\0';
    }

    if(has(NUMBER_OF_USERS_POS)) number_of_users = atoi((const char *)sd_parameters[NUMBER_OF_USERS_POS]);
    if(has(TICKET_NUMBER_POS))   ticket_number = atoi((const char *)sd_parameters[TICKET_NUMBER_POS]);
    if(has(MAX_FUEL_LEVEL_POS))  max_fuel_level = atoi((const char *)sd_parameters[MAX_FUEL_LEVEL_POS]);
    if(has(PRICE_POS))           price = atof((const char *)sd_parameters[PRICE_POS]);
    if(has(BRIGHTNESS_POS))      brightness = atoi((const char *)sd_parameters[BRIGHTNESS_POS]);
    if(has(LLS_ASCII_POS))       lls_ascii = atoi((const char *)sd_parameters[LLS_ASCII_POS]);
    if(has(PORT_POS))            port = atoi((const char *)sd_parameters[PORT_POS]);
    if(has(CLIENT_ID_POS))       client_id = atoi((const char *)sd_parameters[CLIENT_ID_POS]);
    if(has(PRODUCT_ID_POS))      product_id = atoi((const char *)sd_parameters[PRODUCT_ID_POS]);

    // El factor K y el offset se ajustan a mano en la SD. Un renglón vacío o con
    // texto daba 0: el despacho marcaba 0 L y el despacho por cantidad ya no se
    // detenía solo. Si no es un número positivo se conserva el valor por defecto.
    float sd_k_factor = atof((const char *)sd_parameters[K_FACTOR_POS]);
    float sd_offset = atof((const char *)sd_parameters[OFFSET_POS]);

    if(std::isfinite(sd_k_factor) && sd_k_factor > 0.0f)
      k_factor = sd_k_factor;
    else
      logger.logln("Factor K invalido en /Parametros.txt; se usa el valor por defecto.");

    if(std::isfinite(sd_offset) && sd_offset > 0.0f)
      offset = sd_offset;
    else
      logger.logln("Offset invalido en /Parametros.txt; se usa el valor por defecto.");
  }

  // Servidor, MAC de la impresora y datos del negocio del ticket: solo en depuración.
  for(int i = 0; i < 10; i++)
    logger.debugln(parameters[i]);

  // En la SD, un solo renglón con lo que sirve para diagnosticar en campo.
  logger.log("Parametros: servidor ");
  logger.log(server);
  logger.log(":");
  logger.log(port);
  logger.log(", cliente ");
  logger.log(client_id);
  logger.log(", producto ");
  logger.log(product_id);
  logger.log(", precio ");
  logger.log(price);
  logger.log(", factor K ");
  logger.log(k_factor, 6);
  logger.log(", offset ");
  logger.log(offset, 6);
  logger.log(", nivel max ");
  logger.log(max_fuel_level);
  logger.log(", LLS ascii ");
  logger.log(lls_ascii);
  logger.log(", usuarios ");
  logger.log(number_of_users);
  logger.log(", folio ");
  logger.log(ticket_number);
  logger.log(", brillo ");
  logger.logln(brightness);
}

/**
 * @brief Evita repetir folios después de un reinicio.
 *
 * El folio solo se guarda en /Parametros.txt y ese renglón puede volver a un valor
 * anterior: el archivo se restaura del respaldo (que solo se actualiza al cambiar
 * de día) cuando no tiene 21 renglones, se puede editar a mano, y si el equipo se
 * reinicia justo después de un despacho la cola de la SD alcanza a guardar el
 * despacho pero no el folio. /Despachos.txt siempre conserva al menos el último
 * despacho, así que el folio nunca debe quedar por debajo del suyo.
 */
void sync_ticket_number()
{
  char last_dispatch[128] = "";

  if(get_last_dispatch(last_dispatch) != 1)
    return;

  char dispatch_data[14][64] = { 0 };

  if(split_string(last_dispatch, dispatch_data, 14, ';') < 14)
    return;

  uint32_t last_ticket_number = strtoul(dispatch_data[12], nullptr, 10);

  if(last_ticket_number <= ticket_number)
    return;

  logger.log("El folio guardado (");
  logger.log(ticket_number);
  logger.log(") es menor que el del ultimo despacho; se continua desde ");
  logger.logln(last_ticket_number);

  ticket_number = last_ticket_number;

  // Todavía no existen las tareas ni la cola de la SD: se guarda directo.
  char str_ticket_number[12];
  snprintf(str_ticket_number, sizeof(str_ticket_number), "%u", ticket_number);

  const char *param = str_ticket_number;
  uint8_t position = TICKET_NUMBER_POS;
  save_parameter(PARAMETERS_PATH, &param, &position, 1);
}

void config_users()
{
  int lines = get_number_of_lines(USERS_PATH);

  if(lines != number_of_users && !SD.exists(USERS_PATH))
  {
    strncpy(user_names[0], "Usuario temporal", USER_NAME_SIZE);
    strncpy(passwords[0], "1234", USER_PSWD_SIZE);
    user_ids[0] = -1;
    // Sin esto check_password() no lo recorría si /Parametros.txt decía 0 usuarios.
    number_of_users = 1;

    return;
  }
  else if(SD.exists(USERS_PATH) && lines != number_of_users)
  {
    copy_backup(USERS_PATH, USERS_BACKUP_PATH);
    lines = get_number_of_lines(USERS_PATH);
  }

  // read_file() no revisa el tamaño del buffer: no se leen más líneas de las que caben.
  if(lines > MAX_NUMBER_OF_USERS)
    lines = MAX_NUMBER_OF_USERS;

  char sd_user_lines[MAX_NUMBER_OF_USERS][128];
  int read_lines = lines > 0 ? read_file(USERS_PATH, sd_user_lines, lines, '\n') : 0;

  if(read_lines < 0)
    read_lines = 0;

  for(int i = 0; i < read_lines; i++)
  {
    char user_line[3][64];
    split_string(sd_user_lines[i], user_line, 3, ',');
    user_ids[i] = atoi(user_line[0]);
    strncpy(passwords[i], user_line[1], USER_PSWD_SIZE);
    passwords[i][USER_PSWD_SIZE - 1] = '\0';
    strncpy(user_names[i], user_line[2], USER_NAME_SIZE);
    user_names[i][USER_NAME_SIZE - 1] = '\0';

    // Copia para update_user() y para volver a guardar la lista en la SD.
    latest_users[i].id = user_ids[i];
    strncpy(latest_users[i].password, passwords[i], USER_PSWD_SIZE);
    strncpy(latest_users[i].name, user_names[i], USER_NAME_SIZE);

    // Lleva la clave: solo en depuración, nunca en la SD.
    logger.debug(user_ids[i]);
    logger.debug(": ");
    logger.debug(passwords[i]);
    logger.debug(", ");
    logger.debugln(user_names[i]);
  }

  // El número de usuarios es el de las líneas leídas, aunque /Parametros.txt diga otro.
  number_of_users = read_lines;
  latest_users_count = read_lines;
}

static bool parse_tag_validation(const char *p_text, bool *p_value)
{
  if(strcasecmp(p_text, "true") == 0 || strcmp(p_text, "1") == 0)
  {
    *p_value = true;
    return true;
  }

  if(strcasecmp(p_text, "false") == 0 || strcmp(p_text, "0") == 0)
  {
    *p_value = false;
    return true;
  }

  return false;
}

/**
 * @brief Carga la validación del tag que mandó la plataforma la última vez (validarTag).
 *
 * Sin red se despacha con esta. Si /validar-tag.txt no existe (la plataforma todavía no la
 * ha mandado) o no trae 1 o 0, se usa TAG_VALIDATION_DEFAULT. Corre en setup(): no toca la
 * pantalla, que todavía no existe; Screen_Task se la pasa al crearla.
 */
void config_tag_validation()
{
  tag_validation_enabled = TAG_VALIDATION_DEFAULT;
  const char *source = "valor por defecto";

  if(SD.exists(TAG_VALIDATION_PATH))
  {
    char lines[1][128] = { "" };
    bool value = false;

    if(read_file(TAG_VALIDATION_PATH, lines, 1, '\n') >= 1 && parse_tag_validation(lines[0], &value))
    {
      tag_validation_enabled = value;
      source = "guardada en la SD";
    }
    else
      source = "valor por defecto; /validar-tag.txt no trae 1 o 0";
  }

  // En el registro de la SD queda con qué regla arranca el equipo.
  logger.log("Validacion del tag: ");
  logger.log(tag_validation_enabled ? "encendida" : "apagada");
  logger.log(" (");
  logger.log(source);
  logger.logln(").");
}

/**
 * @brief Carga los tags guardados en /tags.txt (una línea "id,identificador" por tag).
 *
 * Si el archivo no existe no hay lista y, con la validación del tag encendida, no se puede
 * despachar hasta que se descargue de la plataforma. Un archivo vacío sí es una lista: la
 * del cliente sin tags, que rechaza todos.
 */
void config_tags()
{
  number_of_tags = 0;
  tags_available = false;

  File file = SD.open(TAGS_PATH, FILE_READ);

  if(!file)
  {
    logger.logln(tag_validation_enabled ? "No hay lista de tags en la SD: no se podra despachar hasta descargarla."
                                        : "No hay lista de tags en la SD; se descargara de la plataforma.");
    return;
  }

  tags_available = true;

  while(file.available() && number_of_tags < MAX_NUMBER_OF_TAGS)
  {
    String line = file.readStringUntil('\n');
    line.trim();

    // "id,identificador,limite". Las listas guardadas antes de la asignación de litros
    // no tienen el tercer campo: esos tags quedan sin límite.
    int comma = line.indexOf(',');

    if(comma < 0)
      continue;

    String identifier = line.substring(comma + 1);
    bool limited = false;
    int last_comma = identifier.lastIndexOf(',');

    if(last_comma >= 0)
    {
      String flag = identifier.substring(last_comma + 1);
      flag.trim();
      limited = flag == "1";
      identifier = identifier.substring(0, last_comma);
    }

    identifier.trim();

    if(identifier.length() == 0)
      continue;

    tag_record *tag = &tags[number_of_tags++];
    tag->id = line.substring(0, comma).toInt();
    strncpy(tag->identifier, identifier.c_str(), sizeof(tag->identifier));
    tag->identifier[sizeof(tag->identifier) - 1] = '\0';
    tag->limited = limited;
  }

  file.close();

  logger.log("Tags cargados de la SD: ");
  logger.logln(number_of_tags);
}

/**
 * 
 * 
 */
void read_api_key()
{
  int lines = get_number_of_lines(API_KEY_PATH);

  if(lines != 1)
  {
    copy_backup(API_KEY_PATH, API_KEY_BACKUP_PATH);
    lines = get_number_of_lines(API_KEY_PATH);
  }

  char sd_line[1][128];

  if(read_file(API_KEY_PATH, sd_line, 1, '\n'))
  {
    strncpy(api_key, sd_line[0], sizeof(api_key));
    logger.debugln(api_key);  // Es una credencial: nunca en la SD.
  }
}

/**
 * @brief Lee el certificado SSL raíz desde la tarjeta SD.
 */
void read_ca_cert()
{
  File cert_file = SD.open(CA_CERT_PATH, FILE_READ);

  if(!cert_file)
  {
    logger.logln("No se encontro el certificado SSL en la SD.");
    return;
  }

  size_t file_size = cert_file.size();

  if(file_size == 0 || file_size >= CA_CERT_SIZE)
  {
    logger.logln("Certificado SSL invalido o excede el buffer.");
    cert_file.close();
    return;
  }

  cert_file.readBytes(ca_cert, file_size);
  ca_cert[file_size] = '\0';
  cert_file.close();

  logger.logln("Certificado SSL cargado desde SD.");
}

/**
 *
 *
 */
void config_github()
{
  int lines = get_number_of_lines(GITHUB_PARAMETERS_PATH);

  if(lines != 4)
  {
    copy_backup(GITHUB_PARAMETERS_PATH, GITHUB_PARAMETERS_BACKUP_PATH);
    lines = get_number_of_lines(GITHUB_PARAMETERS_PATH);
  }

  char gh_parameters[4][128];

  if(read_file(GITHUB_PARAMETERS_PATH, gh_parameters, lines, '\n'))
  {
    for(int i = 0; i < 4; i++)
    {
      strncpy((char *)github_parameters[i], (const char *)gh_parameters[i], github_param_sizes[i] - 1);
      github_parameters[i][github_param_sizes[i] - 1] = '\0';
      logger.debugln(github_parameters[i]);  // El primero es el token de GitHub: nunca en la SD.
    }

    logger.log("Versiones de firmware: ESP32 ");
    logger.log(current_esp32_fw_v);
    logger.log(", display ");
    logger.log(current_display_fw_v);
    logger.log(", impresora ");
    logger.logln(current_printer_fw_v);
  }
}

/**
 * @brief Lee el sensor del gabinete y lo pasa a la pantalla.
 *
 * El estado cambia cuando el pin sostiene el nuevo nivel CABINET_DEBOUNCE_MS, para que
 * un rebote del contacto o ruido en el cable no detengan el despacho ni manden el evento.
 * Con el gabinete abierto y sin el puente de calibración (Screen::cabinet_locked()), los
 * menús bloquean la sesión, el login no deja entrar, y el despacho se detiene y solo se
 * puede terminar. events() manda el evento OPEN_CABINET al abrirse.
 */
void read_cabinet()
{
  static bool last_level_open = false;
  static unsigned long last_change = 0;

  bool level_open = digitalRead(CABINET_PIN) == CABINET_OPEN_STATE;
  unsigned long now = millis();

  if(level_open != last_level_open)
  {
    last_level_open = level_open;
    last_change = now;
  }
  else if(level_open != open_cabinet && now - last_change >= CABINET_DEBOUNCE_MS)
  {
    open_cabinet = level_open;
    logger.logln(open_cabinet ? "Gabinete abierto." : "Gabinete cerrado.");
  }

  screen->set_cabinet_state(open_cabinet);
}

/**
 * @brief Lee y escribe en los pines de entrada/salida del sistema.
 *
 * Esta función se encarga de leer el estado de los pines configurados como entrada y
 * escribir en aquellos configurados como salida. Controla el estado del relé según
 * el modo de operación (despacho o calibración).
 */
void read_write_ios()
{
  read_cabinet();

  bool was_open = dispatching || calibrating;
  bool now_dispatching = screen->get_dispatching();
  bool now_calibrating = screen->get_calibrating();

  // Al cerrar las válvulas se empieza a contar el escurrimiento antes de bajar las
  // banderas, para que la ISR no deje de contar ni un pulso. Si se reanuda, sigue el
  // conteo normal.
  if(now_dispatching || now_calibrating)
    afterflow_active = false;
  else if(was_open)
    begin_afterflow();

  dispatching = now_dispatching;
  calibrating = now_calibrating;

  update_afterflow();

  uint8_t current_relay_states[3];
  if(xQueueReceive(Relay_Queue, (void *)&current_relay_states[0], 0) == pdTRUE)
    relay_control(current_relay_states);
}

/**
 * @brief Controla el estado de los relés del sistema.
 * 
 * Esta función permite activar o desactivar los relés del sistema, controlando así
 * el flujo de combustible y otras funciones de los periféricos.
 * 
 * @param p_relay_states Estado deseado para los relés (activo/inactivo).
 */
void relay_control(uint8_t p_relay_states[3])
{
  digitalWrite(RELAY_PIN_1, p_relay_states[0]);
  digitalWrite(RELAY_PIN_2, p_relay_states[1]);
  digitalWrite(RELAY_PIN_3, p_relay_states[2]);
}

void config_afterflow()
{
  if(!SD.exists(AFTERFLOW_PATH))
    return;

  char lines[2][128] = { "", "" };

  if(read_file(AFTERFLOW_PATH, lines, 2, '\n') < 2)
  {
    logger.logln("No se pudieron leer los tiempos del escurrimiento; se usan los de fabrica.");
    return;
  }

  char *end_min = nullptr;
  char *end_quiet = nullptr;
  unsigned long min_ms = strtoul(lines[0], &end_min, 10);
  unsigned long quiet_ms = strtoul(lines[1], &end_quiet, 10);

  if(end_min == lines[0] || end_quiet == lines[1]
     || min_ms > AFTERFLOW_SETTING_MAX_MS || quiet_ms > AFTERFLOW_SETTING_MAX_MS)
  {
    logger.logln("Tiempos del escurrimiento invalidos en la SD; se usan los de fabrica.");
    return;
  }

  afterflow_min_ms = min_ms;
  afterflow_quiet_ms = quiet_ms;
}

void save_afterflow_times()
{
  char text[32];
  snprintf(text, sizeof(text), "%lu\r\n%lu\r\n", afterflow_min_ms, afterflow_quiet_ms);
  build_sd_info(AFTERFLOW_PATH, text, SAVE_FILE);
}

void begin_afterflow()
{
  // Con los dos tiempos en 0 el escurrimiento está desactivado: el conteo termina al
  // cerrar las válvulas.
  if(afterflow_active || (afterflow_min_ms == 0 && afterflow_quiet_ms == 0))
    return;

  unsigned long now = millis();
  afterflow_start_ms = now;
  afterflow_last_pulse_ms = now;
  afterflow_start_count = flow_counter;
  afterflow_last_count = afterflow_start_count;
  // Al llamarse, "calibrating" todavía indica si lo que se cerró fue una calibración.
  afterflow_calibration = calibrating;
  afterflow_active = true;
}

void update_afterflow()
{
  if(!afterflow_active)
    return;

  unsigned long now = millis();
  uint64_t count = flow_counter;

  if(count != afterflow_last_count)
  {
    afterflow_last_count = count;
    afterflow_last_pulse_ms = now;
  }

  // Termina cuando, pasado el mínimo, el medidor deja de dar pulsos.
  if(now - afterflow_start_ms < afterflow_min_ms || now - afterflow_last_pulse_ms < afterflow_quiet_ms)
    return;

  afterflow_active = false;
  afterflow_measured = true;
  last_afterflow_pulses = (uint32_t)(afterflow_last_count - afterflow_start_count);
  last_afterflow_ms = (uint32_t)(afterflow_last_pulse_ms - afterflow_start_ms);

  char text[112];
  snprintf(text, sizeof(text), "Escurrimiento: %u pulsos = %.0f ml en %u ms",
           (unsigned)last_afterflow_pulses, last_afterflow_pulses * k_factor * offset * 1000.0f,
           (unsigned)last_afterflow_ms);
  calibration_report(text);

  if(afterflow_calibration)
  {
    snprintf(text, sizeof(text), "Total del vertido: %u pulsos = %.2f L",
             (unsigned)afterflow_last_count, afterflow_last_count * k_factor * offset);
    calibration_report(text);
    show_calibration_total();
  }
}

void show_calibration_total()
{
  // Redondeado a centésimas, igual que la consola.
  uint32_t int_measured_liters = (uint32_t)lroundf(flow_counter * k_factor * offset * 100.0f);
  screen->write_to_address(DISPLAY_MEASURED_FLOW_ADDRESS, (uint8_t *)&int_measured_liters, sizeof(int_measured_liters), true);
}

void wait_afterflow()
{
  while(afterflow_active)
  {
    update_afterflow();

    if(afterflow_active)
      vTaskDelay(10 / portTICK_PERIOD_MS);
  }
}

void save_factor(float p_value, uint8_t p_position)
{
  char str_value[16];
  uint32_t value_int = (uint32_t)p_value;
  uint32_t value_dec = (uint32_t)((p_value - value_int) * 1000000.0f);
  snprintf(str_value, sizeof(str_value), "%u.%06u", (unsigned)value_int, (unsigned)value_dec);

  build_sd_info(PARAMETERS_PATH, str_value, SAVE_GENERAL_PARAMETER, p_position);
}

void console_println(const char *p_text)
{
  if(calibration_console)
    Serial.println(p_text);
}

void calibration_report(const char *p_text)
{
  console_println(p_text);

  // En release queda en el log de la SD. En depuración el log es el puerto serie: dentro
  // de la pantalla de calibración está silenciado (no sale doble) y fuera sale como una
  // línea más.
  logger.logln(p_text);
}

void update_calibration_console()
{
  bool active = screen->get_screen_state() == CALIBRATION_SCREEN_STATE;

  if(active == calibration_console)
    return;

  if(!active)
    console_println("=== Fin de la consola de calibracion ===");

  calibration_console = active;

  // En la pantalla de calibración solo se muestran los datos de calibración.
  logger.set_serial_muted(active);

  if(active)
  {
    console_println("");
    console_println("=== Consola de calibracion (escribe \"ayuda\") ===");
    print_calibration_status();
  }
}

void serial_commands()
{
  static char line[65];
  static size_t length = 0;

  while(Serial.available() > 0)
  {
    char c = (char)Serial.read();

    // Fuera de la pantalla de calibración se descarta lo que llegue, para que nada
    // escrito antes se ejecute al entrar.
    if(!calibration_console)
    {
      length = 0;
      continue;
    }

    if(c == '\r' || c == '\n')
    {
      if(length > 0)
      {
        line[length] = '\0';
        length = 0;
        process_console_command(line);
      }

      continue;
    }

    if(length < sizeof(line) - 1)
      line[length++] = c;
  }
}

void process_console_command(char *p_line)
{
  char *command = strtok(p_line, " \t");
  char *argument = strtok(nullptr, " \t");
  char *argument2 = strtok(nullptr, " \t");

  if(!command)
    return;

  for(char *c = command; *c; c++)
    *c = (char)tolower((unsigned char)*c);

  char text[128];

  if(strcmp(command, "ayuda") == 0)
  {
    console_println("Comandos:");
    console_println("  estado                  K, offset, tiempos, ultimo vertido y ultimo escurrimiento");
    console_println("  k <valor>               cambia el factor K (litros por pulso)");
    console_println("  offset <valor>          cambia el ajuste fino (1 = sin ajuste)");
    console_println("  ajuste <litros>         calcula el offset con los litros de la jarra del ultimo vertido");
    console_println("  escurrimiento           muestra los tiempos de espera despues de cerrar las valvulas");
    console_println("  escurrimiento <min> <sin pulsos>");
    console_println("                          cambia los tiempos, en segundos (p. ej. escurrimiento 2 1)");
    console_println("  escurrimiento off       no cuenta el escurrimiento (igual que escurrimiento 0 0)");
    return;
  }

  if(strcmp(command, "estado") == 0)
  {
    print_calibration_status();
    return;
  }

  bool set_k = strcmp(command, "k") == 0;
  bool set_offset = strcmp(command, "offset") == 0;
  bool adjust = strcmp(command, "ajuste") == 0;
  bool set_afterflow = strcmp(command, "escurrimiento") == 0;

  if(!set_k && !set_offset && !adjust && !set_afterflow)
  {
    console_println("Comando desconocido. Escribe \"ayuda\".");
    return;
  }

  if(set_afterflow && !argument)
  {
    format_afterflow_times(text, sizeof(text));
    console_println(text);
    return;
  }

  // Por si quitan el jumper estando en la pantalla de calibración.
  if(!digitalRead(CALIBRATION_PIN))
  {
    console_println("Sin el jumper de calibracion no se pueden cambiar valores.");
    return;
  }

  if(calibrating || afterflow_active)
  {
    console_println("Espera a que termine el vertido.");
    return;
  }

  if(set_afterflow)
  {
    unsigned long times_ms[2] = { 0, 0 };

    if(strcasecmp(argument, "off") != 0)
    {
      // Segundos con decimales, de 0 al máximo permitido.
      const char *values[2] = { argument, argument2 };

      for(int i = 0; i < 2; i++)
      {
        char *end = nullptr;
        float seconds = values[i] ? strtof(values[i], &end) : -1.0f;

        if(!values[i] || end == values[i] || *end != '\0' || !std::isfinite(seconds)
           || seconds < 0.0f || seconds * 1000.0f > AFTERFLOW_SETTING_MAX_MS)
        {
          snprintf(text, sizeof(text), "Escribe dos tiempos en segundos, de 0 a %lu (p. ej. escurrimiento 2 1), u \"off\".",
                   AFTERFLOW_SETTING_MAX_MS / 1000);
          console_println(text);
          return;
        }

        times_ms[i] = (unsigned long)lroundf(seconds * 1000.0f);
      }
    }

    afterflow_min_ms = times_ms[0];
    afterflow_quiet_ms = times_ms[1];
    format_afterflow_times(text, sizeof(text));
    calibration_report(text);
    save_afterflow_times();
    return;
  }

  char *end = nullptr;
  float value = argument ? strtof(argument, &end) : 0.0f;

  if(!argument || end == argument || *end != '\0' || !std::isfinite(value) || value <= 0.0f)
  {
    console_println("Valor invalido: escribe un numero mayor que 0, con punto decimal.");
    return;
  }

  if(set_k)
  {
    snprintf(text, sizeof(text), "K: %.6f -> %.6f", k_factor, value);
    k_factor = value;
    calibration_report(text);
    save_factor(k_factor, K_FACTOR_POS);
    return;
  }

  if(set_offset)
  {
    snprintf(text, sizeof(text), "Offset: %.6f -> %.6f", offset, value);
    offset = value;
    calibration_report(text);
    save_factor(offset, OFFSET_POS);
    return;
  }

  // ajuste <litros de la jarra>: el offset que hace coincidir el último vertido con la jarra.
  if(last_pour_pulses == 0)
  {
    console_println("No hay un vertido medido desde el arranque: haz un despacho o una calibracion.");
    return;
  }

  float new_offset = value / ((float)last_pour_pulses * k_factor);
  float change = (new_offset / offset - 1.0f) * 100.0f;

  // Protección contra errores de captura (p. ej. 2.00 en vez de 20.00).
  if(fabsf(change) > 20.0f)
  {
    snprintf(text, sizeof(text), "El ajuste cambiaria el offset %+.1f %%: revisa los litros, o usa \"offset\" o \"k\".", change);
    console_println(text);
    return;
  }

  snprintf(text, sizeof(text), "Ajuste: jarra %.2f L, medido %.2f L. Offset %.6f -> %.6f (%+.2f %%)",
           value, last_pour_pulses * k_factor * offset, offset, new_offset, change);
  offset = new_offset;
  calibration_report(text);
  save_factor(offset, OFFSET_POS);
}

void print_calibration_status()
{
  char text[128];

  snprintf(text, sizeof(text), "K: %.6f   Offset: %.6f   (%.6f L por pulso)", k_factor, offset, k_factor * offset);
  console_println(text);

  console_println(digitalRead(CALIBRATION_PIN) ? "Jumper de calibracion: puesto"
                                               : "Jumper de calibracion: quitado (no se pueden cambiar valores)");

  format_afterflow_times(text, sizeof(text));
  console_println(text);

  if(parameters_note[0] != '\0')
  {
    snprintf(text, sizeof(text), "Al arrancar: %s", parameters_note);
    console_println(text);
  }

  if(last_pour_pulses == 0)
    snprintf(text, sizeof(text), "Ultimo vertido: ninguno desde el arranque");
  else if(last_pour_ticket > 0)
    snprintf(text, sizeof(text), "Ultimo vertido: despacho folio %05u, %u pulsos = %.2f L",
             (unsigned)last_pour_ticket, (unsigned)last_pour_pulses, last_pour_pulses * k_factor * offset);
  else
    snprintf(text, sizeof(text), "Ultimo vertido: calibracion, %u pulsos = %.2f L",
             (unsigned)last_pour_pulses, last_pour_pulses * k_factor * offset);

  console_println(text);

  if(afterflow_measured)
    snprintf(text, sizeof(text), "Ultimo escurrimiento: %u pulsos = %.0f ml en %u ms",
             (unsigned)last_afterflow_pulses, last_afterflow_pulses * k_factor * offset * 1000.0f, (unsigned)last_afterflow_ms);
  else
    snprintf(text, sizeof(text), "Ultimo escurrimiento: ninguno desde el arranque");

  console_println(text);

  // El valor que compensaba el escurrimiento antes de medirlo: ahora lo cobraría dos veces.
  if(fabsf(offset - 1.017915f) < 0.0000005f && (afterflow_min_ms > 0 || afterflow_quiet_ms > 0))
    console_println("AVISO: el offset 1.017915 compensaba el escurrimiento, que ahora se mide. Escribe \"offset 1\".");
}

void format_afterflow_times(char *p_text, size_t p_size)
{
  if(afterflow_min_ms == 0 && afterflow_quiet_ms == 0)
    snprintf(p_text, p_size, "Escurrimiento: desactivado (se deja de contar al cerrar las valvulas)");
  else
    snprintf(p_text, p_size, "Escurrimiento: minimo %.1f s, termina tras %.1f s sin pulsos",
             afterflow_min_ms / 1000.0f, afterflow_quiet_ms / 1000.0f);
}

/**
 * 
 * 
 */
void check_reset()
{
  if(rtc_data[RTC_HOUR_INDEX] == 3 && rtc_data[RTC_MINUTE_INDEX] == 0 && rtc_data[RTC_SECOND_INDEX] > 0 && rtc_data[RTC_SECOND_INDEX] < 5)
  {
    // Sin cortar a la mitad un cambio de /Eventos.txt de HTTP_Task. El candado ya no se
    // suelta: nadie vuelve a tocar el archivo antes del reinicio.
    lock_events_file(EVENTS_RESTART_WAIT_MS);
    ESP.restart();
  }
}

/**
 * 
 * 
 */
void check_printer()
{
  unsigned long current_millis = millis();
  static unsigned long last_millis = 0;
  /// Ya se registró la desconexión: los reintentos cada 30 s no se repiten en la SD.
  static bool disconnection_logged = false;

  if(printer_connected == 1 && disconnection_logged)
  {
    logger.logln("Impresora conectada.");
    disconnection_logged = false;
  }

  if(printer_connected == 0 && current_millis - last_millis > 30000 && !dispatching && !calibrating)
  {
    if(!disconnection_logged)
    {
      logger.logln("Impresora no conectada; se reintenta cada 30 s.");
      disconnection_logged = true;
    }
    else
      logger.debugln("Conectando a impresora...");

    printer->reset_printer();
    last_millis = current_millis;
  }
}

/**
 * @brief Lee el nivel y la temperatura del sensor LLS.
 *
 * La primera lectura se hace al arrancar General_Task y después cada LLS_READ_INTERVAL_MS.
 * Cada lectura hace hasta LLS_READ_ATTEMPTS intentos, separados LLS_ATTEMPT_DELAY_MS, y
 * LLS::send_command() vacía la entrada antes de cada petición: un error pasajero ya no
 * cuenta como sensor desconectado. Si se necesitó más de un intento, queda en el log.
 *
 * Si fallan todos, se manda FUEL_SENSOR_DISCONNECTED (una vez, hasta que vuelva a
 * responder) y se reintenta cada LLS_RETRY_INTERVAL_MS. Mientras tanto se conservan el
 * último nivel y la última temperatura válidos, en la pantalla y en los eventos. Antes de
 * la primera lectura válida valen 0.
 */
void get_lls_data()
{
  static unsigned long last_millis = 0;
  static unsigned long interval = 0;      // 0: la primera lectura se hace de inmediato.
  static bool sensor_connected = true;    // Evita repetir FUEL_SENSOR_DISCONNECTED en cada reintento.
  static status last_error = LLS::NO_DEVICE_ERROR;

  unsigned long current_millis = millis();

  if(current_millis - last_millis < interval)
    return;

  last_millis = current_millis;

  status l_status = LLS::NO_DEVICE_ERROR;
  status first_error = LLS::NO_DEVICE_ERROR;
  uint8_t attempt;

  for(attempt = 1; attempt <= LLS_READ_ATTEMPTS; attempt++)
  {
    if(attempt > 1)
      vTaskDelay(LLS_ATTEMPT_DELAY_MS / portTICK_PERIOD_MS);

    l_status = lls_device->read_lls_data(0x01);

    if(l_status == LLS::NO_DEVICE_ERROR)
      break;

    if(attempt == 1)
      first_error = l_status;
  }

  if(l_status == LLS::NO_DEVICE_ERROR)
  {
    lls_fuel_level = lls_device->get_fuel_level(0x01);
    lls_temp = lls_device->get_temperature(0x01);

    if(!sensor_connected)
    {
      logger.logln("Sensor LLS respondio de nuevo.");
    }
    else if(attempt > 1)
    {
      // Sin los reintentos esto habría sido un "sensor desconectado": dice qué tan seguido
      // falla la comunicación.
      logger.log("Lectura LLS correcta al intento ");
      logger.log(attempt);
      logger.log(" (error del primero: ");
      logger.log(first_error);
      logger.logln(")");
    }

    // El nivel y la temperatura ya viajan en el evento FUEL_LEVEL.
    logger.debug("Fuel: ");
    logger.debugln(lls_fuel_level);

    logger.debug("Temp: ");
    logger.debugln(lls_temp);

    trigger_event(FUEL_LEVEL);

    sensor_connected = true;
    last_error = LLS::NO_DEVICE_ERROR;
    interval = LLS_READ_INTERVAL_MS;
  }
  else
  {
    // Cualquier error (timeout, CRC, encabezado, dirección o nivel fuera de rango) en
    // todos los intentos se trata como sensor no disponible y se reintenta en poco tiempo.
    // En la SD solo queda el primer error y cada cambio de código, no cada reintento de 30 s.
    if(l_status != last_error)
    {
      logger.log("Error LLS: ");
      logger.log(l_status);
      logger.log(" en ");
      logger.log(LLS_READ_ATTEMPTS);
      logger.logln(" intentos (se reintenta cada 30 s)");
    }
    else
    {
      logger.debug("Error LLS: ");
      logger.debugln(l_status);
    }

    last_error = l_status;

    // El nivel y la temperatura se quedan en la última lectura válida: el aviso de sensor
    // desconectado ya le dice a la plataforma que no están al día.

    if(sensor_connected)
    {
      trigger_event(FUEL_SENSOR_DISCONNECTED);
      sensor_connected = false;
    }

    interval = LLS_RETRY_INTERVAL_MS;
  }
}

/**
 * @brief Lee el lector RFID para el despacho.
 *
 * El tag solo se lee cuando la pantalla de despacho lo pide, cada
 * RFID_DISPATCH_READ_INTERVAL_MS:
 * - Para iniciar ("iniciar"): el primer tag registrado en la plataforma pasa a ser el
 *   tag del despacho y la pantalla empieza a despachar. Un tag que no está registrado
 *   solo muestra el motivo, y se sigue leyendo.
 * - Para reanudar ("iniciar" en una pausa): solo cuenta el tag que inició el despacho.
 *   Otro tag muestra "Tag diferente", y se sigue leyendo.
 * Mientras se despacha no se lee: el despacho ya no se pausa por no leer el tag. La
 * sesión de lectura (Screen::get_tag_session()) es la misma desde "iniciar" hasta que
 * termina el despacho, así que el tag del despacho se conserva en las pausas.
 *
 * Fuera de eso solo se consulta el lector cada RFID_CHECK_INTERVAL_MS, para avisar
 * si se desconectó. Se reporta desconectado tras RFID_MAX_TIMEOUTS consultas seguidas
 * sin respuesta, y vuelve a estar conectado con cualquier respuesta, con o sin tag.
 */
void get_rfid_data()
{
  static unsigned long last_millis = 0;
  /// Sesión de lectura de la pantalla que se está atendiendo.
  static uint8_t session = 0;
  /// Ya se leyó el tag que inició el despacho de esta sesión.
  static bool has_dispatch_tag = false;
  /// Tag que inició el despacho.
  static uint32_t dispatch_tag = 0;
  /// Último tag rechazado, para no repetir el log en cada lectura mientras siga frente al lector.
  static uint32_t last_rejected_tag = UINT32_MAX;
  /// Consultas seguidas en las que el lector no respondió.
  static uint8_t timeouts = 0;

  bool reading = screen->get_screen_state() == DISPATCH_SCREEN_STATE && screen->get_tag_reading();
  uint8_t current_session = screen->get_tag_session();

  // Cada sesión (de "iniciar" al final del despacho) empieza sin tag de despacho. No se
  // borra al dejar de leer: en una pausa se reanuda con el mismo tag.
  if(current_session != session)
  {
    session = current_session;
    has_dispatch_tag = false;
    last_rejected_tag = UINT32_MAX;
  }

  unsigned long current_millis = millis();
  bool confirming = timeouts > 0 && timeouts < RFID_MAX_TIMEOUTS;
  unsigned long interval = (reading || confirming) ? RFID_DISPATCH_READ_INTERVAL_MS : RFID_CHECK_INTERVAL_MS;

  if(current_millis - last_millis < interval)
    return;

  last_millis = current_millis;

  uint8_t *tag_data;
  status rfid_status = rfid_device->get_tag_data(&tag_data, RFID_READER_ADDR);
  bool tag_read = rfid_status == MT124::READ_TAG_SUCCESSFULLY;

  if(rfid_status == MT124::TIMEOUT_ERROR)
  {
    if(timeouts < RFID_MAX_TIMEOUTS && ++timeouts == RFID_MAX_TIMEOUTS && !rfid_disconnected_event_flag)
    {
      logger.logln("El lector RFID no responde.");
      trigger_event(RFID_READER_DISCONNECTED);
      rfid_disconnected_event_flag = true;
    }
  }
  else
  {
    // Respondió, con o sin tag: está conectado.
    if(rfid_disconnected_event_flag)
      logger.logln("El lector RFID volvio a responder.");

    timeouts = 0;
    rfid_disconnected_event_flag = false;
  }

  // La lectura tarda de 100 a 200 ms: si mientras tanto se dejó de leer, se terminó o se
  // volvió a iniciar la sesión, el resultado ya no aplica.
  if(!reading || !screen->get_tag_reading() || screen->get_tag_session() != session)
    return;

  // Sin tag frente al lector se sigue esperando, con el último mensaje en la pantalla.
  if(!tag_read)
    return;

  uint32_t int_tag = (uint32_t)((tag_data[0] << 16) | (tag_data[1] << 8) | tag_data[2]);
  char read_tag[16];
  snprintf(read_tag, sizeof(read_tag), "%010u", int_tag);

  if(has_dispatch_tag)
  {
    // En una pausa solo se reanuda con el tag que inició el despacho.
    if(int_tag == dispatch_tag)
    {
      screen->set_tag_status(session, true, nullptr);
      logger.logln("Se volvio a leer el tag del despacho: se reanuda.");
    }
    else
    {
      screen->set_tag_status(session, false, other_tag_message);

      if(int_tag != last_rejected_tag)
      {
        logger.log("Tag diferente al del despacho: ");
        logger.logln(read_tag);
        last_rejected_tag = int_tag;
      }
    }

    return;
  }

  // Para iniciar: solo se despacha con un tag registrado en la plataforma y, si tiene
  // límite, con una asignación vigente hoy que todavía tenga saldo.
  tag_record tag = {};
  uint32_t allocation_id = 0;
  float allowance = -1.0f;
  tag_status_t tag_status = find_tag(read_tag, &tag);

  if(tag_status == TAG_REGISTERED)
    tag_status = check_allocation(&tag, &allocation_id, &allowance);

  if(tag_status == TAG_REGISTERED)
  {
    // En el evento viaja el identificador tal como está en la plataforma.
    snprintf(str_tag, sizeof(str_tag), "\"%s\"", tag.identifier);
    dispatch_tag = int_tag;
    has_dispatch_tag = true;

    // El saldo va antes del aviso de tag detectado: la pantalla lo usa al arrancar.
    screen->set_tag_allowance(session, allocation_id, allowance);
    screen->set_tag_status(session, true, nullptr);

    logger.log("Tag valido, inicia el despacho: ");
    logger.logln(str_tag);

    if(allocation_id > 0)
    {
      logger.log("Saldo de la asignacion ");
      logger.log(allocation_id);
      logger.log(": ");
      logger.log(allowance, 2);
      logger.logln(" L");
    }
  }
  else
  {
    const char *message = unregistered_tag_message;
    const char *log_text = "Tag no registrado: ";

    switch(tag_status)
    {
      case TAG_NO_LIST:       message = no_tag_list_message;   log_text = "Sin lista de tags; se rechaza el tag "; break;
      case TAG_NO_ALLOCATION: message = no_allocation_message; log_text = "Tag con limite sin asignacion vigente: "; break;
      case TAG_NO_BALANCE:    message = no_balance_message;    log_text = "Tag con limite sin saldo: "; break;
      default: break;
    }

    screen->set_tag_status(session, false, message);

    if(int_tag != last_rejected_tag)
    {
      logger.log(log_text);
      logger.logln(read_tag);
      last_rejected_tag = int_tag;
    }
  }
}

void build_sd_info(const char *p_path, const char *p_data, save_type_t p_type, uint8_t p_pos, bool p_delete)
{
  sd_info_struct sd_info{};
  memset(&sd_info, 0, sizeof(sd_info));
  strncpy(sd_info.data, p_data, sizeof(sd_info.data));
  sd_info.data[sizeof(sd_info.data) - 1] = '\0';
  strncpy(sd_info.path, p_path, sizeof(sd_info.path));
  sd_info.path[sizeof(sd_info.path) - 1] = '\0';
  sd_info.save_type = p_type;
  sd_info.position = p_pos;
  sd_info.delete_info = p_delete;

  if(xQueueSend(SD_Write_Queue, &sd_info, pdMS_TO_TICKS(10)) != pdTRUE)
    logger.logln("No se pudo guardar la información en la tarjeta SD.");
}

void save_to_sd()
{
  sd_info_struct sd_info;
  if(xQueueReceive(SD_Write_Queue, &sd_info, 0) == pdTRUE)
  {
    switch(sd_info.save_type)
    {
      case SAVE_EVENT:
        save_event(sd_info.data);
      break;

      case SAVE_DISPATCH:
        save_dispatch(sd_info.data, sd_info.delete_info);
      break;

      case SAVE_USERS_LIST:
        save_users_to_sd();
      break;

      case SAVE_TAGS_LIST:
        save_tags_to_sd();
      break;

      case SAVE_ALLOCATIONS_LIST:
        save_allocations_to_sd();
      break;

      case SAVE_FILE:
        if(!write_to_file(sd_info.path, sd_info.data))
          logger.logln("No se pudo guardar el archivo.");
      break;

      case SAVE_GENERAL_PARAMETER:
      case SAVE_GITHUB_PARAMETER:
      case SAVE_API_KEY:
      case SAVE_USER:
        const char *ptr = sd_info.data;
        save_parameter(sd_info.path, &ptr, &sd_info.position, 1);
      break;
    }
  }
}

/**
 * @brief Envía datos de evento al servidor.
 * 
 * Esta función se encarga de enviar los datos de un evento al servidor a través de
 * HTTP. Si el envío falla, intenta guardar el evento para un envío posterior.
 * 
 * @param p_json  Puntero a la estructura de evento JSON a enviar.
 * @return        true: El envío fue exitoso.
 * @return        false: El envío falló y se guardó el evento localmente.
 */
bool send_data(json_event_struct *p_json)
{
  char json[MAX_EVENT_JSON_LENGTH]  = "";

  build_event_json(p_json, json, sizeof(json));

  // Si no se envía queda en /Eventos.txt; si se envía, lo tiene la plataforma.
  logger.debugln(json);

  xSemaphoreTake(http_mutex, portMAX_DELAY);
  bool send = send_data(json);
  xSemaphoreGive(http_mutex);

  http_client->flush_headers();

  // Directo a la SD: antes iba por SD_Write_Queue, y con esa cola llena el evento se perdía.
  // save_event() toma el candado de /Eventos.txt, así que se puede llamar desde esta tarea.
  if(!send)
    save_event(json);
  else if(p_json->allocation_id > 0)
    confirm_consumption(p_json->allocation_id, parse_centiliters(p_json->quantity_dispatched));

  return send;
}

static bool build_event_json(const json_event_struct *p_event, char *p_json, size_t p_size)
{
  char allocation_field[32] = "";

  // Sin asignación (tag sin límite u otro evento) el campo se omite, como permite la
  // plataforma: el evento queda igual al formato anterior y lo acepta un servidor
  // que todavía no tiene las asignaciones.
  if(p_event->allocation_id > 0)
    snprintf(allocation_field, sizeof(allocation_field), ",\"idAsignacion\":%lu", (unsigned long)p_event->allocation_id);

  int length = snprintf(p_json, p_size, "[{\"fecha\":\"20%02u-%02u-%02uT%02u:%02u:%02u\",\"idEvento\":%u,\"folio\":%s,\"nivel\":%u,\"temperatura\":%d,\"energia\":%u.%02u,\"abierto\":%u,\"clave\":%s,\"idUsuario\":%s,\"cantidad\":%s,\"tag\":%s%s}]",
                        p_event->year, p_event->month, p_event->day, p_event->hour, p_event->minute, p_event->second, p_event->event, p_event->ticket_number, p_event->fuel_level, p_event->fuel_temp, p_event->int_battery_level, p_event->dec_battery_level, p_event->open,
                        p_event->password, p_event->user_id, p_event->quantity_dispatched, p_event->tag, allocation_field);

  p_json[p_size - 1] = '\0';

  // Recortado sería JSON inválido y el servidor rechazaría el lote donde se guarde.
  if(length < 0 || length >= (int)p_size)
  {
    logger.logln("El evento no cabe en MAX_EVENT_JSON_LENGTH.");
    return false;
  }

  return true;
}

static void store_event(const json_event_struct *p_event)
{
  char json[MAX_EVENT_JSON_LENGTH] = "";

  build_event_json(p_event, json, sizeof(json));
  logger.debugln(json);

  // save_event() registra si no se pudo guardar.
  save_event(json);
}

/**
 * @brief Envía datos JSON al servidor a través de HTTP.
 * 
 * Esta función se encarga de realizar el envío de datos JSON al servidor utilizando
 * una petición HTTP. Retorna el estado del envío.
 * 
 * @param p_json  Puntero a la cadena de datos JSON a enviar.
 * @return        true: Si el envío fue exitoso.
 * @return        false: Si el envío falló.
 */
bool send_data(const char *p_json)
{
  char length[6] = "";
  snprintf(length, sizeof(length), "%u", strlen(p_json));
  
  length[sizeof(length - 1)] = '\0';

  http_client->set_server(server);
  http_client->set_port(port);
  http_client->set_endpoint(data_endpoint);
  http_client->set_secure(use_tls());
  http_client->set_header("Host", server, 0);
  http_client->set_header("Content-Type", "application/json", 1);
  http_client->set_header("Content-Length", length, 2);
  http_client->set_header("x-api-key", api_key, 3);

  int code = http_client->send_data_to_server((uint8_t *)p_json, strlen(p_json));
  note_platform_result(code);

  return code / 200 == 1;
}

/**
 * @brief Actualiza los datos de un producto en el servidor.
 * 
 * Esta función se encarga de enviar los datos actualizados de un producto al servidor
 * para su modificación en la base de datos.
 * 
 * @param p_json  Puntero a la estructura de actualización JSON con los datos del producto.
 * @return        true Si la actualización fue exitosa.
 * @return        false Si la actualización falló.
 */
bool update_data(json_update_struct *p_json)
{
  char json[MAX_UPDATE_JSON_LENGTH] = "";
  snprintf(json, sizeof(json) - 1, "{\"nombre\":\"%s\",\"precio\":%s}", p_json->product, p_json->price);

  json[sizeof(json) - 1] = '\0';
  logger.debugln(json);

  char endpoint[32];
  snprintf(endpoint, sizeof(endpoint), "%s/%u", product_endpoint, p_json->id);

  xSemaphoreTake(http_mutex, portMAX_DELAY);
  bool update = update_data(json, endpoint);
  xSemaphoreGive(http_mutex);

  http_client->flush_headers();

  return update;
}

/**
 * @brief Actualiza los datos de un producto en el servidor a través de HTTP.
 * 
 * Esta función envía los datos de un producto al servidor para su actualización en
 * la base de datos. Retorna el estado de la operación.
 * 
 * @param p_json  Puntero a la cadena de datos JSON con la información del producto.
 * @return        true Si la actualización fue exitosa.
 * @return        false Si la actualización falló.
 */
bool update_data(const char *p_json, const char *p_endpoint)
{
  char length[6] = "";
  snprintf(length, sizeof(length), "%u", strlen(p_json));
  length[sizeof(length - 1)] = '\0';

  http_client->set_endpoint(p_endpoint);
  http_client->set_server(server);
  http_client->set_port(port);  
  http_client->set_header("Host", server, 0);
  http_client->set_header("Content-Type", "application/json", 1);
  http_client->set_header("Content-Length", length, 2);
  http_client->set_header("x-api-key", api_key, 3);
  http_client->set_secure(use_tls());

  int code = http_client->update_data((uint8_t *)p_json, strlen(p_json) + 1);
  note_platform_result(code);

  return code / 200 == 1;
}

/**
 * @brief Dispara un evento en el sistema.
 * 
 * Esta función se encarga de preparar y disparar un evento en el sistema, llenando
 * los datos necesarios como fecha, hora, nivel de combustible, entre otros.
 * 
 * @param p_event     Evento a disparar.
 * @param p_password  Contraseña del usuario (opcional).
 * @param p_quantity  Cantidad despachada (opcional).
 */
void trigger_event(json_event p_event, bool p_use_password, float p_quantity, bool p_use_tag, uint32_t p_allocation_id)
{
  static_assert(sizeof(((json_event_struct *)nullptr)->tag) >= sizeof(str_tag),
                "json_event_struct::tag debe poder guardar str_tag completo");
  static_assert(sizeof(((json_event_struct *)nullptr)->password) >= USER_PSWD_SIZE + 2,
                "json_event_struct::password debe poder guardar la clave entre comillas");

  json_event_struct json_struct = {};
  static const char *null_text = "null";

  json_struct.fuel_level = lls_fuel_level;
  json_struct.fuel_temp = lls_temp;
  // Se redondea a centésimas antes de separar entero y decimales. Restar la parte
  // entera y multiplicar por 100 truncaba, y sin "%02u" en send_data se perdía el
  // cero: 12.07 V se enviaba como "energia":12.6.
  uint16_t centivolts = voltage > 0.0f ? (uint16_t)lroundf(voltage * 100.0f) : 0;
  json_struct.int_battery_level = (uint8_t)(centivolts / 100);
  json_struct.dec_battery_level = (uint8_t)(centivolts % 100);
  json_struct.year = rtc_data[RTC_YEAR_INDEX];
  json_struct.month = rtc_data[RTC_MONTH_INDEX];
  json_struct.day = rtc_data[RTC_DAY_INDEX];
  json_struct.hour = rtc_data[RTC_HOUR_INDEX];
  json_struct.minute = rtc_data[RTC_MINUTE_INDEX];
  json_struct.second = rtc_data[RTC_SECOND_INDEX];
  json_struct.event = p_event;
  json_struct.open = open_cabinet;
  json_struct.allocation_id = p_allocation_id;

  if(p_event == FUEL_DISPATCHED)
    snprintf(json_struct.ticket_number, sizeof(json_struct.ticket_number), "\"%u\"", ticket_number);
  else
    strncpy(json_struct.ticket_number, null_text, sizeof(json_struct.ticket_number));

  // Se copian al evento (ver json_event_struct). Antes se guardaba un puntero a un
  // buffer estático que el siguiente evento borraba: un inicio de sesión que esperaba
  // en la cola sin red se guardó como "clave":, y el servidor rechazaba el lote entero.
  if(p_use_password && active_password != nullptr)
    snprintf(json_struct.password, sizeof(json_struct.password), "\"%s\"", active_password);
  else
    snprintf(json_struct.password, sizeof(json_struct.password), "%s", null_text);

  snprintf(json_struct.tag, sizeof(json_struct.tag), "%s", (p_use_tag && str_tag[0] != '\0') ? str_tag : null_text);

  if(p_use_password)
    snprintf(json_struct.user_id, sizeof(json_struct.user_id), "%u", user_ids[user_index]);
  else
    strncpy(json_struct.user_id, null_text, sizeof(json_struct.user_id));
  
  if(p_quantity != 0)
  {
    // Misma operación que usa el display ((uint32_t)(volumen * 100), ver
    // dispatch_state en State.cpp), para que el servidor reciba los mismos litros
    // que vio el usuario. Restar la parte entera primero a veces daba un centavo menos.
    uint32_t cents_quantity = (uint32_t)(p_quantity * 100);

    snprintf(json_struct.quantity_dispatched, sizeof(json_struct.quantity_dispatched), "%u.%02u", cents_quantity / 100, cents_quantity % 100);
  }
  else 
    strncpy(json_struct.quantity_dispatched, null_text, sizeof(json_struct.quantity_dispatched));

  if(xQueueSend(Event_Queue, (void *)&json_struct, pdMS_TO_TICKS(10)) == pdTRUE)
  {
    logger.debugln("Enviando evento...");
    return;
  }

  // HTTP_Task no está vaciando la cola (atorada o esperando la red). Antes el evento se perdía
  // sin dejar rastro; ahora se guarda y send_last_events() lo manda después. Escribir aquí en
  // la SD detiene un momento a la tarea que lo dispara: en el despacho ya están los relés
  // apagados.
  logger.log("Cola de eventos llena: el evento ");
  logger.log((unsigned int)p_event);
  logger.logln(" se guarda en la SD.");
  store_event(&json_struct);
}

/**
 * @brief Dispara una actualización en el sistema.
 * 
 * Esta función se encarga de preparar y disparar una actualización de precio en el
 * sistema, llenando los datos necesarios como el nuevo precio y el producto afectado.
 * 
 * @param p_update  Actualización a disparar.
 * @param p_price   Nuevo precio del producto.
 * @param p_product Producto afectado por la actualización.
 */
void trigger_update(json_update p_update, const char *p_price, const char *p_product, uint32_t p_id)
{
  json_update_struct json_struct;

  json_struct.update = p_update;
  json_struct.id = p_id;
  json_struct.product = p_product;
  strncpy(json_struct.price, p_price, sizeof(json_struct.price));

  json_struct.price[sizeof(json_struct.price) - 1] = '\0';

  xQueueSend(Update_Queue, (void *)&json_struct, pdMS_TO_TICKS(10));
}

/**
 * @brief Verifica y ejecuta los disparadores de eventos y actualizaciones.
 * 
 * Esta función se encarga de comprobar si hay eventos o actualizaciones pendientes
 * de ser enviados y los procesa en consecuencia.
 */
void check_events()
{
  json_event_struct json_struct;

  // Sin red, todo a la SD sin intentar conectar. Antes se quedaban hasta 10 eventos solo en
  // RAM, y un corte de luz los borraba. Al volver la red, send_last_events() los manda en lotes.
  if(!ethernet_begin)
  {
    while(xQueueReceive(Event_Queue, (void *)&json_struct, 0) == pdTRUE)
      store_event(&json_struct);

    return;
  }

  if(xQueueReceive(Event_Queue, (void *)&json_struct, 0) == pdTRUE)
    send_data(&json_struct);
}

void check_updates()
{
  json_update_struct json_struct;

  if(!ethernet_begin)
    return;

  if(xQueueReceive(Update_Queue, (void *)&json_struct, 0) == pdTRUE)
    update_data(&json_struct);  
}

/**
 * @brief Repara en su lugar los valores vacíos de un evento guardado ("clave":, -> "clave":null,).
 *
 * Las versiones anteriores podían guardar en /Eventos.txt eventos con la clave vacía
 * (ver trigger_event()). Sin repararlos, el servidor rechaza el lote completo y los
 * eventos válidos guardados con ellos ya nunca se envían.
 *
 * @param p_json  Fragmento JSON de un evento (se modifica).
 * @param p_size  Tamaño del buffer de p_json.
 * @return        Número de valores reparados, o -1 si la reparación no cabe en el buffer.
 */
static int repair_empty_json_values(char *p_json, size_t p_size)
{
  int repaired = 0;
  char *p = p_json;

  while((p = strchr(p, ':')) != nullptr)
  {
    if(p[1] != ',' && p[1] != '}')
    {
      p++;
      continue;
    }

    if(strlen(p_json) + 4 >= p_size)
      return -1;

    memmove(p + 5, p + 1, strlen(p + 1) + 1);
    memcpy(p + 1, "null", 4);
    repaired++;
    p += 5;
  }

  return repaired;
}

/**
 * @brief Envía al servidor, en un solo lote, los eventos guardados en /Eventos.txt.
 *
 * Manda los EVENTS_PER_BATCH más viejos y, si el servidor los acepta, los borra del
 * archivo. Los pedazos de eventos cortados se descartan al borrar.
 */
void send_last_events()
{
  if(!ethernet_begin)
    return;

  /// El último envío de pendientes falló: con el servidor caído no se repite cada minuto.
  static bool send_failed = false;

  char events[EVENTS_PER_BATCH][EVENT_TEXT_SIZE] = { 0 };
  size_t read_bytes = 0;
  size_t discarded = 0;

  // Los más viejos primero. Al enviarlos se borran los read_bytes del inicio del archivo:
  // los eventos que se guarden mientras tanto quedan después y no se tocan.
  int n_events = get_events(events, EVENTS_PER_BATCH, &read_bytes, &discarded);

  if(n_events <= 0)
  {
    if(n_events < 0)
      logger.logln("No se pudieron leer los eventos guardados.");
    else if(read_bytes > 0)
    {
      // Solo quedaban pedazos de eventos cortados: se limpian.
      if(discarded > 0)
      {
        logger.log("Se descartaron ");
        logger.log(discarded);
        logger.logln(" pedazos de eventos incompletos.");
      }

      if(!erase_events(read_bytes))
        logger.logln("No se pudieron eliminar los eventos.");
    }
    else
      logger.debugln("No hay eventos en la cola.");

    http_client->flush_headers();
    return;
  }

  for(int i = 0; i < n_events; i++)
  {
    int repaired = repair_empty_json_values(events[i], sizeof(events[i]));

    if(repaired > 0)
      logger.logln("Evento guardado con valores vacios: se envia con null.");
    else if(repaired < 0)
      logger.logln("Evento guardado con valores vacios que no se pudieron reparar.");
  }

  logger.debugln("Enviando eventos guardados...");

  // Un solo "[" al inicio y un solo "]" al final: antes cada evento traía su terminador
  // y un evento de más en el archivo dejaba el lote terminado en ",".
  char json[EVENTS_PER_BATCH * (EVENT_TEXT_SIZE + 1) + 2];

  if(build_event_batch(json, sizeof(json), events, n_events) == 0)
  {
    logger.logln("No hay espacio suficiente en el buffer.");
    return;
  }

  logger.debugln(json);

  xSemaphoreTake(http_mutex, portMAX_DELAY);
  bool state = send_data(json);
  xSemaphoreGive(http_mutex);
  http_client->flush_headers();

  if(!state)
  {
    if(!send_failed)
    {
      logger.log("No se pudieron enviar ");
      logger.log(n_events);
      logger.logln(" eventos guardados; se reintenta cada minuto.");
    }
    else
      logger.debugln("No se pudieron enviar los eventos guardados.");

    send_failed = true;
    return;
  }

  send_failed = false;

  logger.log("Se enviaron ");
  logger.log(n_events);
  logger.logln(" eventos guardados.");

  if(discarded > 0)
  {
    logger.log("Se descartaron ");
    logger.log(discarded);
    logger.logln(" pedazos de eventos incompletos.");
  }

  // La plataforma ya sumó estos despachos a "consumidos" de su asignación.
  confirm_batch_consumption(json);

  if(!erase_events(read_bytes))
    logger.logln("No se pudieron eliminar los eventos.");
}

/**
 * @brief Decide si se manda una alerta, con tiempo mínimo, histéresis y límite de frecuencia.
 *
 * - Tiempo mínimo: la condición debe mantenerse ALERT_CONFIRM_MS seguidos.
 * - Histéresis: después de mandarla, se vuelve a habilitar solo cuando la condición está
 *   claramente despejada ALERT_REARM_MS seguidos.
 * - Límite: entre dos envíos pasan al menos ALERT_MIN_INTERVAL_MS, aunque ya se haya vuelto
 *   a habilitar. Si al cumplirse la condición sigue confirmada, se manda en ese momento.
 *
 * @param p_alert   Estado de la alerta.
 * @param p_active  La condición está presente en esta muestra.
 * @param p_cleared La condición está claramente despejada en esta muestra. Nunca es true junto
 *                  con p_active; con los dos en false (zona de histéresis) se reinician los
 *                  dos tiempos.
 * @param p_now     millis() actual.
 * @return Lo que hay que hacer con la alerta.
 */
static alert_action update_alert(alert_state *p_alert, bool p_active, bool p_cleared, unsigned long p_now)
{
  if(p_active && !p_alert->active)
    p_alert->active_since = p_now;

  if(p_cleared && !p_alert->cleared)
    p_alert->cleared_since = p_now;

  p_alert->active = p_active;
  p_alert->cleared = p_cleared;

  if(!p_alert->armed)
  {
    if(p_cleared && p_now - p_alert->cleared_since >= ALERT_REARM_MS)
    {
      p_alert->armed = true;
      return ALERT_REARMED;
    }

    return ALERT_IDLE;
  }

  if(!p_active || p_now - p_alert->active_since < ALERT_CONFIRM_MS)
    return ALERT_IDLE;

  if(p_alert->sent && p_now - p_alert->last_sent < ALERT_MIN_INTERVAL_MS)
  {
    // Se registra una sola vez por envío: si la condición entra y sale, no llena el log.
    if(p_alert->held)
      return ALERT_IDLE;

    p_alert->held = true;
    return ALERT_HELD;
  }

  p_alert->armed = false;
  p_alert->sent = true;
  p_alert->last_sent = p_now;
  p_alert->held = false;

  return ALERT_SEND;
}

/**
 * @brief Registra en el log lo que pasó con una alerta. El voltaje sirve también para la
 *        impresora: una caída de voltaje puede reiniciar la placa de la impresora.
 *
 * @param p_name   Nombre de la alerta.
 * @param p_action Resultado de update_alert().
 */
static void log_alert(const char *p_name, alert_action p_action)
{
  if(p_action == ALERT_IDLE)
    return;

  logger.log(p_name);

  if(p_action == ALERT_SEND)
    logger.log(": se envia la alerta");
  else if(p_action == ALERT_REARMED)
    logger.log(": se despejo; se vuelve a habilitar la alerta");
  else
  {
    logger.log(": se retiene la alerta, ya se envio una hace menos de ");
    logger.log(ALERT_MIN_INTERVAL_MS / 3600000UL);
    logger.log(" h");
  }

  logger.log(" (");
  logger.log((double)voltage);
  logger.logln(" V).");
}

/**
 * @brief Procesa los eventos del sistema y activa los disparadores correspondientes.
 *
 * Esta función se encarga de verificar el estado de los sensores y periféricos del
 * sistema y dispara los eventos correspondientes en base a la lógica de negocio.
 */
void events()
{
  if(open_cabinet && !open_cabinet_event_flag)
  {
    trigger_event(OPEN_CABINET);
    open_cabinet_event_flag = true;
  }
  else if(!open_cabinet)
    open_cabinet_event_flag = false;

  unsigned long now = millis();
  alert_action action;

  // Con la bomba o la impresora trabajando, la carga baja el voltaje: esas muestras no
  // cuentan como batería baja y reinician el tiempo mínimo. Un despacho largo dura más
  // que ALERT_CONFIRM_MS.
  bool under_load = dispatching || calibrating || printing;
  bool battery_low = !under_load && voltage < LOW_BATTERY_THRESHOLD_V;
  bool battery_ok = voltage >= LOW_BATTERY_REARM_V;

  action = update_alert(&low_battery_alert, battery_low, battery_ok, now);

  if(action == ALERT_SEND)
    trigger_event(LOW_BATTERY);

  log_alert("Bateria baja", action);

  // printer_connected también queda en 0 cuando falla una lectura I2C de la placa de la
  // impresora, aunque la impresora siga conectada.
  action = update_alert(&printer_alert, printer_connected == 0, printer_connected == 1, now);

  if(action == ALERT_SEND)
    trigger_event(PRINTER_DISCONNECTED);

  log_alert("Impresora desconectada", action);
}

/**
 * @brief Descarga de la plataforma los datos que el equipo necesita para operar.
 *
 * Primero consulta el registro del dispositivo (por si su cliente cambió), luego
 * los usuarios y tags de ese cliente y al final el precio del producto. Cada lista
 * reemplaza a la anterior solo si se descargó completa; si no, se conserva la de
 * la SD. Todo se filtra únicamente por cliente.
 *
 * @return true si se descargaron las listas de usuarios y de tags.
 */
bool sync_platform_data()
{
  logger.debugln("Descargando datos de la plataforma...");

  sync_device();

  bool users_synced = sync_users();
  bool tags_synced = sync_tags();

  // Si falla no se reintenta la descarga completa cada 5 min: sync_limits() la repite
  // cada 30 min y con cada aviso, y mientras tanto se usan las de la SD.
  sync_allocations();
  sync_product();

  return users_synced && tags_synced;
}

/**
 * @brief Último resultado de un endpoint de la plataforma, para que platform_get() registre en
 *        la SD solo los cambios.
 */
struct platform_endpoint_state
{
  char path[32];  ///< Ruta sin la consulta, p. ej. "/api/usuarios". Vacía = espacio libre.
  int code;       ///< 0 si respondió bien; si no, el código HTTP o el error de la librería.
};

/// Uno por endpoint: dispositivos, usuarios, tags, asignaciones y productos, y uno de sobra.
/// Por endpoint y no uno solo: si solo falla uno (en producción /api/asignaciones responde 401
/// y los demás bien), uno global registraría una falla y una recuperación en cada ciclo.
static platform_endpoint_state platform_states[6] = {};

/**
 * @brief Guarda el resultado de un endpoint y regresa el anterior.
 *
 * @param p_endpoint Endpoint completo; la consulta (desde '?') no cuenta.
 * @param p_code     0 si respondió bien; si no, el código de la falla.
 * @return El resultado anterior de ese endpoint (0 la primera vez). Con la tabla llena regresa
 *         un valor distinto de p_code, para que el resultado sí se registre.
 */
static int platform_result_update(const char *p_endpoint, int p_code)
{
  size_t length = strcspn(p_endpoint, "?");

  if(length >= sizeof(platform_states[0].path))
    length = sizeof(platform_states[0].path) - 1;

  platform_endpoint_state *free_slot = nullptr;

  for(platform_endpoint_state &state : platform_states)
  {
    if(state.path[0] == '\0')
    {
      if(!free_slot)
        free_slot = &state;

      continue;
    }

    if(strlen(state.path) == length && strncmp(state.path, p_endpoint, length) == 0)
    {
      int previous = state.code;
      state.code = p_code;
      return previous;
    }
  }

  if(!free_slot)
    return p_code == 0 ? -1 : 0;

  memcpy(free_slot->path, p_endpoint, length);
  free_slot->path[length] = '\0';
  free_slot->code = p_code;

  return 0;
}

/**
 * @brief Texto de los errores de la librería HTTP (códigos negativos, ver Global_Client.h).
 */
static const char *http_error_text(int p_code)
{
  switch(p_code)
  {
    case HTTP_ERROR_NOT_CONNECTED:     return "sin conexion";
    case HTTP_ERROR_READ_TIMEOUT:      return "tiempo agotado";
    case HTTP_ERROR_NO_STREAM:         return "sin contenido";
    case HTTP_ERROR_NO_DEFINED_SERVER: return "sin servidor";
    case HTTP_INVALID_REQUEST:         return "peticion invalida";
    case HTTP_ERROR_BUFFER_OVERFLOW:   return "respuesta demasiado grande";
    default:                           return "desconocido";
  }
}

const char *platform_get(const char *p_endpoint, int *p_status)
{
  if(p_status)
    *p_status = 0;

  if(!ethernet_begin)
    return nullptr;

  logger.debug("GET ");
  logger.debugln(p_endpoint);

  xSemaphoreTake(http_mutex, portMAX_DELAY);
  http_client->set_server(server);
  http_client->set_endpoint(p_endpoint);
  http_client->set_port(port);
  http_client->set_secure(use_tls());
  http_client->set_header("Host", server, 0);
  http_client->set_header("Content-Type", "application/json", 1);
  http_client->set_header("x-api-key", api_key, 2);
  int length = http_client->get_data_from_server(platform_buffer, sizeof(platform_buffer));
  http_client->flush_headers();

  // Se lee con el mutex tomado: Websocket_Task también usa http_client (descarga de firmware).
  int http_status = http_client->get_last_status();
  note_platform_result(http_status);

  xSemaphoreGive(http_mutex);

  if(p_status)
    *p_status = http_status;

  // El valor de retorno de get_data_from_server() es el largo de la respuesta o un error de
  // la librería; el código HTTP (401, 500...) solo está en http_status. Con 2xx y sin
  // cuerpo válido, el error es el del retorno.
  int code = 0;

  if(length <= 0)
  {
    code = (http_status / 100 == 2) ? length : http_status;

    if(code == 0)
      code = HTTP_ERROR_NO_STREAM;
  }

  // En la SD solo los cambios: la primera falla de la racha, un código distinto y la
  // recuperación. Antes cada reintento escribía una línea (5 cada 5 min sin plataforma).
  int previous = platform_result_update(p_endpoint, code);

  char path[sizeof(platform_states[0].path)];
  snprintf(path, sizeof(path), "%.*s", (int)strcspn(p_endpoint, "?"), p_endpoint);

  if(code == 0)
  {
    if(previous != 0)
    {
      logger.log("La plataforma vuelve a responder GET ");
      logger.log(path);
      logger.logln(".");
    }

    return (const char *)platform_buffer;
  }

  if(code == previous)
  {
    logger.debug("Sigue sin respuesta valida GET ");
    logger.debug(path);
    logger.debug(", codigo: ");
    logger.debugln(code);
    return nullptr;
  }

  if(code >= 100)
  {
    logger.log("La plataforma rechazo GET ");
    logger.log(path);
    logger.log(": HTTP ");
    logger.log(code);
    logger.logln(".");
  }
  else
  {
    logger.log("Sin respuesta de la plataforma en GET ");
    logger.log(path);
    logger.log(": error ");
    logger.log(code);
    logger.log(" (");
    logger.log(http_error_text(code));
    logger.logln(").");
  }

  return nullptr;
}

const char *find_platform_list(const char *p_json)
{
  const char *data = parser.find_root_value(p_json, "data");

  if(data && *data == '[')
    return data;

  if(data && *data == '{')
    return parser.find_root_array(data, "elementos");

  return nullptr;
}

/**
 * @brief Toma validarTag del dispositivo que regresó la plataforma y, si cambió, lo guarda en
 *        /validar-tag.txt.
 *
 * Con null, sin el campo o con otro valor se conserva el último: mientras la plataforma no lo
 * mande, solo queda en el log de depuración, no en la SD. Aplica desde el siguiente "iniciar".
 *
 * @param p_object Objeto del dispositivo, ya con parser.parse_json().
 */
static void update_tag_validation(const char *p_object)
{
  char text[8];
  bool is_null = false;
  bool value = false;

  if(!parser.get_value_text(p_object, 0, "validarTag", text, sizeof(text), &is_null) || is_null)
  {
    logger.debugln("La plataforma no mando validarTag; se conserva la validacion del tag.");
    return;
  }

  if(!parse_tag_validation(text, &value))
  {
    logger.debug("validarTag no es true ni false: ");
    logger.debugln(text);
    return;
  }

  if(value == tag_validation_enabled)
    return;

  tag_validation_enabled = value;
  build_sd_info(TAG_VALIDATION_PATH, value ? "1\n" : "0\n", SAVE_FILE);

  logger.logln(value ? "La plataforma encendio la validacion del tag: se pide tag para iniciar y reanudar."
                     : "La plataforma apago la validacion del tag: se despacha sin tag.");
}

/**
 * @brief Consulta el registro del dispositivo y actualiza el id de cliente y la validación
 *        del tag (validarTag).
 *
 * Se busca con ?identificador=<MAC>: GET /api/dispositivos/<MAC> no sirve porque
 * la plataforma toma la MAC como id numérico y regresa otro dispositivo.
 */
bool sync_device()
{
  char endpoint[96];
  snprintf(endpoint, sizeof(endpoint), "%s?identificador=%s&listado=true", device_endpoint, device_name);

  const char *json = platform_get(endpoint);

  if(!json)
    return false;

  const char *cursor = find_platform_list(json);

  if(!cursor)
  {
    logger.logln("Respuesta inesperada al consultar el dispositivo.");
    return false;
  }

  const char *object;
  size_t length;

  while(parser.next_array_object(&cursor, &object, &length))
  {
    if(parser.parse_json(object, length) < 1)
      continue;

    char identifier[32];

    // Por si la plataforma ignora el filtro y regresa todos los dispositivos.
    if(!parser.get_value_text(object, 0, "identificador", identifier, sizeof(identifier)) || strcasecmp(identifier, device_name) != 0)
      continue;

    // Antes que el cliente, para que aplique aunque el dispositivo no tenga cliente.
    update_tag_validation(object);

    char str_client_id[12];
    int client_index = parser.json_find_key_in_object(object, 0, "cliente");

    if(client_index < 0 || !parser.get_value_text(object, client_index, "id", str_client_id, sizeof(str_client_id)))
    {
      logger.logln("El dispositivo no tiene cliente asignado en la plataforma.");
      return false;
    }

    uint32_t platform_client_id = strtoul(str_client_id, nullptr, 10);

    if(platform_client_id != 0 && platform_client_id != client_id)
    {
      logger.log("Id de cliente actualizado desde la plataforma: ");
      logger.logln(platform_client_id);

      client_id = platform_client_id;
      build_sd_info(PARAMETERS_PATH, str_client_id, SAVE_GENERAL_PARAMETER, CLIENT_ID_POS);
    }

    return true;
  }

  logger.log("El dispositivo ");
  logger.log(device_name);
  logger.logln(" no esta registrado en la plataforma.");
  return false;
}

/**
 * @brief Descarga los usuarios del cliente que pueden iniciar sesión en el equipo.
 *
 * Mismos criterios que el simulador y que el firmware anterior: del cliente del
 * dispositivo, con perfil despachador, supervisor o administrador y con clave. La
 * clave debe caber en USER_PSWD_SIZE (4 dígitos): una más larga se recortaría y
 * entraría con solo sus primeros dígitos, así que ese usuario se excluye.
 */
bool sync_users()
{
  if(client_id == 0)
  {
    logger.logln("Sin id de cliente: no se descargan los usuarios.");
    return false;
  }

  char endpoint[64];
  snprintf(endpoint, sizeof(endpoint), "%s%u&listado=true", users_endpoint, client_id);

  const char *json = platform_get(endpoint);

  if(!json)
    return false;

  const char *cursor = find_platform_list(json);

  if(!cursor)
  {
    logger.logln("Respuesta inesperada al descargar los usuarios.");
    return false;
  }

  static user_record downloaded[MAX_NUMBER_OF_USERS];
  int count = 0;
  const char *object;
  size_t length;
  user_json_struct user;

  while(parser.next_array_object(&cursor, &object, &length))
  {
    if(parser.parse_json(object, length) < 1)
      continue;

    parser.parse_user(object, 0, &user);

    const char *profile = strlwr(user.profile.name);
    const char *reason = nullptr;

    if(user.client.id != 0 && (uint32_t)user.client.id != client_id)
      reason = "otro cliente";
    else if(strcmp(profile, "despachador") && strcmp(profile, "supervisor") && strcmp(profile, "administrador"))
      reason = "perfil sin acceso";
    else if(user.password[0] == '\0')
      reason = "sin clave";
    else if(strlen(user.password) > USER_PSWD_SIZE - 1)
      reason = "clave de mas de 4 digitos";
    else if(count >= MAX_NUMBER_OF_USERS)
      reason = "la lista esta llena";

    if(reason)
    {
      logger.debug("Usuario sin acceso: ");
      logger.debug(user.name);
      logger.debug(" ");
      logger.debug(user.last_name);
      logger.debug(" (");
      logger.debug(reason);
      logger.debugln(")");
      continue;
    }

    user_record *record = &downloaded[count++];
    record->id = user.id;
    strncpy(record->password, user.password, sizeof(record->password));
    record->password[sizeof(record->password) - 1] = '\0';
    snprintf(record->name, sizeof(record->name), "%s %s", user.name, user.last_name);

    // La coma separa los campos de /usuarios.txt.
    for(char *c = record->name; *c; c++)
      if(*c == ',')
        *c = ' ';
  }

  // Una lista vacía casi siempre es un error de configuración en la plataforma;
  // aplicarla dejaría el equipo sin nadie que pueda iniciar sesión.
  if(count == 0)
  {
    logger.logln("La plataforma no regreso usuarios con acceso; se conserva la lista actual.");
    return true;
  }

  xSemaphoreTake(lists_mutex, portMAX_DELAY);
  memcpy(latest_users, downloaded, sizeof(user_record) * count);
  latest_users_count = count;
  users_update_pending = true;
  xSemaphoreGive(lists_mutex);

  build_sd_info(USERS_PATH, "", SAVE_USERS_LIST);

  logger.log("Usuarios con acceso: ");
  logger.logln(count);
  return true;
}

/**
 * @brief Descarga los tags activos del cliente y reemplaza la lista local.
 *
 * Una lista vacía sí se aplica: el cliente no tiene tags y se rechaza cualquiera.
 * Los tags con estatus false (dados de baja) no se guardan.
 */
bool sync_tags()
{
  if(client_id == 0)
  {
    logger.logln("Sin id de cliente: no se descargan los tags.");
    return false;
  }

  // La plataforma ya restringe los tags al cliente de la API key; el filtro por cliente
  // de abajo queda por si responde también los de otros clientes.
  char endpoint[64];
  snprintf(endpoint, sizeof(endpoint), "%s?listado=true&estatus=true", tags_endpoint);

  const char *json = platform_get(endpoint);

  if(!json)
    return false;

  const char *cursor = find_platform_list(json);

  if(!cursor)
  {
    logger.logln("Respuesta inesperada al descargar los tags.");
    return false;
  }

  static tag_record downloaded[MAX_NUMBER_OF_TAGS];
  int count = 0;
  const char *object;
  size_t length;

  while(parser.next_array_object(&cursor, &object, &length))
  {
    if(parser.parse_json(object, length) < 1)
      continue;

    tag_record record = {};
    char text[16];
    bool is_null = false;

    if(!parser.get_value_text(object, 0, "identificador", record.identifier, sizeof(record.identifier)) || record.identifier[0] == '\0')
      continue;

    // El identificador viaja entre comillas en los eventos.
    if(strpbrk(record.identifier, "\"\\"))
    {
      logger.log("Tag ignorado por tener comillas o diagonales: ");
      logger.logln(record.identifier);
      continue;
    }

    int client_index = parser.json_find_key_in_object(object, 0, "cliente");

    if(client_index > 0 && parser.get_value_text(object, client_index, "id", text, sizeof(text)) && strtoul(text, nullptr, 10) != client_id)
      continue;

    if(parser.get_value_text(object, 0, "estatus", text, sizeof(text), &is_null) && !is_null && (strcmp(text, "false") == 0 || strcmp(text, "0") == 0))
      continue;

    if(count >= MAX_NUMBER_OF_TAGS)
    {
      logger.logln("Hay mas tags que MAX_NUMBER_OF_TAGS; se ignoran los demas.");
      break;
    }

    if(parser.get_value_text(object, 0, "id", text, sizeof(text)))
      record.id = atoi(text);

    // Sin el campo (versión anterior de la plataforma), el tag no tiene límite.
    record.limited = parser.get_value_text(object, 0, "limite", text, sizeof(text), &is_null) && !is_null &&
                     (strcmp(text, "true") == 0 || strcmp(text, "1") == 0);

    downloaded[count++] = record;

    logger.debug(record.limited ? "Tag registrado con limite: " : "Tag registrado: ");
    logger.debugln(record.identifier);
  }

  xSemaphoreTake(lists_mutex, portMAX_DELAY);
  memcpy(tags, downloaded, sizeof(tag_record) * count);
  number_of_tags = count;
  tags_available = true;
  xSemaphoreGive(lists_mutex);

  build_sd_info(TAGS_PATH, "", SAVE_TAGS_LIST);

  logger.log("Tags activos: ");
  logger.logln(count);
  return true;
}

/**
 * @brief Descarga el producto del cliente y actualiza su nombre, id y precio.
 *
 * Se elige por id de producto (/Parametros.txt); si no hay id, por nombre, y si
 * el cliente tiene un solo producto, ese. El precio llega como texto ("23.78").
 */
bool sync_product()
{
  if(client_id == 0)
    return false;

  char endpoint[64];
  snprintf(endpoint, sizeof(endpoint), "%s?cliente=%u&listado=true", product_endpoint, client_id);

  const char *json = platform_get(endpoint);

  if(!json)
    return false;

  const char *cursor = find_platform_list(json);

  if(!cursor)
  {
    logger.logln("Respuesta inesperada al descargar los productos.");
    return false;
  }

  const char *object;
  size_t length;
  int client_products = 0;
  bool found = false;
  int found_id = 0;
  float found_price = 0.0f;
  char found_name[PRODUCT_SIZE] = "";

  while(!found && parser.next_array_object(&cursor, &object, &length))
  {
    if(parser.parse_json(object, length) < 1)
      continue;

    char text[16];
    int client_index = parser.json_find_key_in_object(object, 0, "cliente");

    if(client_index > 0 && parser.get_value_text(object, client_index, "id", text, sizeof(text)) && strtoul(text, nullptr, 10) != client_id)
      continue;

    char name[PRODUCT_SIZE];
    int id = parser.get_value_text(object, 0, "id", text, sizeof(text)) ? atoi(text) : 0;
    parser.get_value_text(object, 0, "nombre", name, sizeof(name));
    float product_price = parser.get_value_text(object, 0, "precio", text, sizeof(text)) ? atof(text) : 0.0f;

    client_products++;

    bool is_first = client_products == 1;
    bool matches = product_id != 0 ? (uint32_t)id == product_id : strcasecmp(name, product) == 0;

    // El primero se guarda por si resulta ser el único producto del cliente.
    if(matches || (is_first && product_id == 0))
    {
      found_id = id;
      found_price = product_price;
      strncpy(found_name, name, sizeof(found_name));
      found_name[sizeof(found_name) - 1] = '\0';
      found = matches;
    }
  }

  if(!found && !(product_id == 0 && client_products == 1))
  {
    logger.logln("No se encontro el producto del dispositivo en la plataforma.");
    return false;
  }

  if(found_price <= 0.0f)
  {
    logger.logln("El producto no tiene un precio valido en la plataforma.");
    return false;
  }

  if(fabsf(found_price - price) > 0.001f)
  {
    char str_price[16];
    snprintf(str_price, sizeof(str_price), "%.2f", found_price);

    price = found_price;

    if(screen)
      screen->set_price(price);

    build_sd_info(PARAMETERS_PATH, str_price, SAVE_GENERAL_PARAMETER, PRICE_POS);

    logger.log("Precio actualizado desde la plataforma: ");
    logger.logln(price);
  }

  if(found_name[0] != '\0' && strcmp(found_name, product) != 0)
  {
    strncpy(product, found_name, sizeof(product));
    product[sizeof(product) - 1] = '\0';
    build_sd_info(PARAMETERS_PATH, product, SAVE_GENERAL_PARAMETER, PRODUCT_POS);
  }

  if(found_id != 0 && (uint32_t)found_id != product_id)
  {
    char str_product_id[12];
    snprintf(str_product_id, sizeof(str_product_id), "%d", found_id);

    product_id = found_id;
    build_sd_info(PARAMETERS_PATH, str_product_id, SAVE_GENERAL_PARAMETER, PRODUCT_ID_POS);
  }

  return true;
}

void apply_pending_users()
{
  xSemaphoreTake(lists_mutex, portMAX_DELAY);

  if(users_update_pending)
  {
    for(int i = 0; i < MAX_NUMBER_OF_USERS; i++)
    {
      bool in_list = i < latest_users_count;

      user_ids[i] = in_list ? latest_users[i].id : 0;
      strncpy(passwords[i], in_list ? latest_users[i].password : "", USER_PSWD_SIZE);
      passwords[i][USER_PSWD_SIZE - 1] = '\0';
      strncpy(user_names[i], in_list ? latest_users[i].name : "", USER_NAME_SIZE);
      user_names[i][USER_NAME_SIZE - 1] = '\0';
    }

    number_of_users = latest_users_count;
    users_update_pending = false;

    logger.log("Lista de usuarios aplicada: ");
    logger.logln(number_of_users);
  }

  xSemaphoreGive(lists_mutex);
}

void save_users_to_sd()
{
  File file = SD.open(USERS_PATH, FILE_WRITE);

  if(!file)
  {
    logger.logln("No se pudo guardar la lista de usuarios.");
    return;
  }

  xSemaphoreTake(lists_mutex, portMAX_DELAY);
  int count = latest_users_count;

  for(int i = 0; i < count; i++)
  {
    file.print(latest_users[i].id);
    file.print(',');
    file.print(latest_users[i].password);
    file.print(',');
    file.print(latest_users[i].name);
    file.print("\r\n");
  }

  xSemaphoreGive(lists_mutex);
  file.close();

  // config_users() compara este número con las líneas del archivo al arrancar.
  char str_count[6];
  snprintf(str_count, sizeof(str_count), "%d", count);
  const char *param = str_count;
  uint8_t pos = NUMBER_OF_USERS_POS;
  save_parameter(PARAMETERS_PATH, &param, &pos, 1);

  logger.log("Usuarios guardados en la SD: ");
  logger.logln(count);
}

void save_tags_to_sd()
{
  File file = SD.open(TAGS_PATH, FILE_WRITE);

  if(!file)
  {
    logger.logln("No se pudo guardar la lista de tags.");
    return;
  }

  xSemaphoreTake(lists_mutex, portMAX_DELAY);
  int count = number_of_tags;

  for(int i = 0; i < count; i++)
  {
    file.print(tags[i].id);
    file.print(',');
    file.print(tags[i].identifier);
    file.print(tags[i].limited ? ",1" : ",0");
    file.print("\r\n");
  }

  xSemaphoreGive(lists_mutex);
  file.close();

  logger.log("Tags guardados en la SD: ");
  logger.logln(count);
}

tag_status_t find_tag(const char *p_tag, tag_record *p_record)
{
  tag_status_t result = TAG_NOT_REGISTERED;

  xSemaphoreTake(lists_mutex, portMAX_DELAY);

  if(!tags_available)
    result = TAG_NO_LIST;
  else
  {
    for(int i = 0; i < number_of_tags; i++)
    {
      if(same_tag(p_tag, tags[i].identifier))
      {
        *p_record = tags[i];
        result = TAG_REGISTERED;
        break;
      }
    }
  }

  xSemaphoreGive(lists_mutex);

  return result;
}

/**
 * @brief Convierte una cantidad en litros ("37.5", "100", 35.20) a centésimas de litro.
 * @return Centésimas de litro, o 0 si el texto no es un número.
 */
static int32_t parse_centiliters(const char *p_text)
{
  char *end = nullptr;
  double liters = strtod(p_text, &end);

  if(end == p_text)
    return 0;

  return (int32_t)llround(liters * 100.0);
}

/**
 * @brief Convierte una fecha "AAAA-MM-DD" (o el inicio de "AAAA-MM-DDThh:mm...") a AAAAMMDD.
 * @return La fecha como número, o 0 si no es válida.
 */
static uint32_t parse_date(const char *p_text)
{
  unsigned year = 0, month = 0, day = 0;

  if(sscanf(p_text, "%4u-%2u-%2u", &year, &month, &day) != 3 || year < 2000 || month < 1 || month > 12 || day < 1 || day > 31)
    return 0;

  return year * 10000 + month * 100 + day;
}

/// Fecha del reloj del equipo como AAAAMMDD (hora local, como las fechas de la plataforma).
static uint32_t today_date()
{
  return (2000 + rtc_data[RTC_YEAR_INDEX]) * 10000UL + rtc_data[RTC_MONTH_INDEX] * 100UL + rtc_data[RTC_DAY_INDEX];
}

bool sync_allocations()
{
  char endpoint[96];
  snprintf(endpoint, sizeof(endpoint), "%s?dispositivo=%s&vigentes=true", allocations_endpoint, device_name);

  const char *json = platform_get(endpoint);

  if(!json)
    return false;

  const char *cursor = find_platform_list(json);

  if(!cursor)
  {
    logger.logln("Respuesta inesperada al descargar las asignaciones.");
    return false;
  }

  static allocation_record downloaded[MAX_NUMBER_OF_ALLOCATIONS];
  int count = 0;
  const char *object;
  size_t length;

  while(parser.next_array_object(&cursor, &object, &length))
  {
    if(parser.parse_json(object, length) < 1)
      continue;

    allocation_record record = {};
    char text[32];
    bool is_null = false;

    if(!parser.get_value_text(object, 0, "id", text, sizeof(text)) || (record.id = strtoul(text, nullptr, 10)) == 0)
      continue;

    // La plataforma solo manda las activas; una cancelada que llegue se descarta igual.
    if(parser.get_value_text(object, 0, "estatus", text, sizeof(text), &is_null) && !is_null && (strcmp(text, "false") == 0 || strcmp(text, "0") == 0))
      continue;

    int tag_index = parser.json_find_key_in_object(object, 0, "tag");

    if(tag_index > 0)
    {
      if(parser.get_value_text(object, tag_index, "id", text, sizeof(text)))
        record.tag_id = atoi(text);

      parser.get_value_text(object, tag_index, "identificador", record.identifier, sizeof(record.identifier));
    }

    if(record.tag_id <= 0 && record.identifier[0] == '\0')
      continue;

    if(parser.get_value_text(object, 0, "litros", text, sizeof(text)))
      record.liters = parse_centiliters(text);

    if(parser.get_value_text(object, 0, "consumidos", text, sizeof(text), &is_null) && !is_null)
      record.consumed = parse_centiliters(text);

    if(parser.get_value_text(object, 0, "fechaInicio", text, sizeof(text)))
      record.start_date = parse_date(text);

    if(parser.get_value_text(object, 0, "fechaFin", text, sizeof(text)))
      record.end_date = parse_date(text);

    if(record.start_date == 0 || record.end_date == 0)
    {
      logger.log("Asignacion ignorada por fechas invalidas: ");
      logger.logln(record.id);
      continue;
    }

    if(count >= MAX_NUMBER_OF_ALLOCATIONS)
    {
      logger.logln("Hay mas asignaciones que MAX_NUMBER_OF_ALLOCATIONS; se ignoran las demas.");
      break;
    }

    downloaded[count++] = record;
  }

  xSemaphoreTake(lists_mutex, portMAX_DELAY);

  // Lo despachado aquí que la plataforma no ha confirmado no viene en "consumidos":
  // se conserva para la misma asignación.
  for(int i = 0; i < count; i++)
  {
    for(int j = 0; j < number_of_allocations; j++)
    {
      if(allocations[j].id == downloaded[i].id)
      {
        downloaded[i].pending = allocations[j].pending;
        break;
      }
    }
  }

  memcpy(allocations, downloaded, sizeof(allocation_record) * count);
  number_of_allocations = count;
  xSemaphoreGive(lists_mutex);

  build_sd_info(ALLOCATIONS_PATH, "", SAVE_ALLOCATIONS_LIST);

  logger.log("Asignaciones de litros: ");
  logger.logln(count);
  return true;
}

void sync_limits()
{
  sync_tags();
  sync_allocations();
}

void config_allocations()
{
  number_of_allocations = 0;

  File file = SD.open(ALLOCATIONS_PATH, FILE_READ);

  if(!file)
    return;

  while(file.available() && number_of_allocations < MAX_NUMBER_OF_ALLOCATIONS)
  {
    // "id,tag_id,litros,consumidos,pendientes,inicio,fin,identificador" (litros en centésimas).
    String line = file.readStringUntil('\n');
    line.trim();

    allocation_record record = {};
    unsigned long id = 0, start = 0, end = 0;
    long liters = 0, consumed = 0, pending = 0;
    int consumed_chars = 0;

    if(sscanf(line.c_str(), "%lu,%d,%ld,%ld,%ld,%lu,%lu,%n", &id, &record.tag_id, &liters, &consumed, &pending, &start, &end, &consumed_chars) != 7 || id == 0)
      continue;

    record.id = id;
    record.liters = liters;
    record.consumed = consumed;
    record.pending = pending;
    record.start_date = start;
    record.end_date = end;
    strncpy(record.identifier, line.c_str() + consumed_chars, sizeof(record.identifier));
    record.identifier[sizeof(record.identifier) - 1] = '\0';

    allocations[number_of_allocations++] = record;
  }

  file.close();

  logger.log("Asignaciones cargadas de la SD: ");
  logger.logln(number_of_allocations);
}

void save_allocations_to_sd()
{
  File file = SD.open(ALLOCATIONS_PATH, FILE_WRITE);

  if(!file)
  {
    logger.logln("No se pudieron guardar las asignaciones.");
    return;
  }

  xSemaphoreTake(lists_mutex, portMAX_DELAY);

  for(int i = 0; i < number_of_allocations; i++)
  {
    const allocation_record *a = &allocations[i];
    char line[128];
    snprintf(line, sizeof(line), "%lu,%d,%ld,%ld,%ld,%lu,%lu,%s\r\n", (unsigned long)a->id, a->tag_id, (long)a->liters,
             (long)a->consumed, (long)a->pending, (unsigned long)a->start_date, (unsigned long)a->end_date, a->identifier);
    file.print(line);
  }

  xSemaphoreGive(lists_mutex);
  file.close();
}

tag_status_t check_allocation(const tag_record *p_tag, uint32_t *p_allocation_id, float *p_liters)
{
  *p_allocation_id = 0;
  *p_liters = -1.0f;

  if(!p_tag->limited)
    return TAG_REGISTERED;

  uint32_t today = today_date();
  tag_status_t result = TAG_NO_ALLOCATION;

  xSemaphoreTake(lists_mutex, portMAX_DELAY);

  for(int i = 0; i < number_of_allocations; i++)
  {
    const allocation_record *a = &allocations[i];
    bool same = (a->tag_id > 0 && p_tag->id > 0) ? a->tag_id == p_tag->id : same_tag(a->identifier, p_tag->identifier);

    // Ambas fechas cuentan. La plataforma no deja dos asignaciones traslapadas del mismo
    // tag, así que la que contiene hoy es la única que aplica.
    if(!same || today < a->start_date || today > a->end_date)
      continue;

    int32_t balance = a->liters - a->consumed - a->pending;

    if(balance > 0)
    {
      *p_allocation_id = a->id;
      *p_liters = balance / 100.0f;
      result = TAG_REGISTERED;
    }
    else
      result = TAG_NO_BALANCE;

    break;
  }

  xSemaphoreGive(lists_mutex);

  return result;
}

/**
 * Ajusta el consumo local de una asignación y lo guarda.
 * @param p_pending  Centésimas que se suman (o restan) a lo despachado sin confirmar.
 * @param p_consumed Centésimas que se suman a lo consumido según la plataforma.
 */
static void change_consumption(uint32_t p_allocation_id, int32_t p_pending, int32_t p_consumed)
{
  bool found = false;

  xSemaphoreTake(lists_mutex, portMAX_DELAY);

  for(int i = 0; i < number_of_allocations; i++)
  {
    if(allocations[i].id == p_allocation_id)
    {
      int32_t pending = allocations[i].pending + p_pending;
      allocations[i].pending = pending > 0 ? pending : 0;
      allocations[i].consumed += p_consumed;
      found = true;
      break;
    }
  }

  xSemaphoreGive(lists_mutex);

  // Se guarda en cada despacho: un reinicio no debe regresarle litros al tag.
  if(found)
    build_sd_info(ALLOCATIONS_PATH, "", SAVE_ALLOCATIONS_LIST);
}

void add_pending_consumption(uint32_t p_allocation_id, int32_t p_centiliters)
{
  change_consumption(p_allocation_id, p_centiliters, 0);
}

/**
 * La plataforma ya lo sumó a sus consumidos, pero el equipo no lo sabe hasta la siguiente
 * descarga: se pasa de pendiente a consumido para que el saldo no regrese mientras tanto.
 * La descarga reemplaza consumido con el valor de la plataforma, que ya lo incluye. Envío y
 * descarga corren en HTTP_Task, así que no se intercalan.
 */
void confirm_consumption(uint32_t p_allocation_id, int32_t p_centiliters)
{
  change_consumption(p_allocation_id, -p_centiliters, p_centiliters);
}

/**
 * @brief Marca como confirmado el consumo de los despachos de un lote ya aceptado (201).
 * @param p_json Lote JSON enviado: uno o varios eventos con "idAsignacion" y "cantidad".
 */
static void confirm_batch_consumption(const char *p_json)
{
  static const char *allocation_key = "\"idAsignacion\":";
  static const char *quantity_key = "\"cantidad\":";

  // Cada evento es un objeto plano: se recorre de "{" en "{".
  for(const char *event = strchr(p_json, '{'); event; event = strchr(event + 1, '{'))
  {
    const char *event_end = strchr(event, '}');

    if(!event_end)
      break;

    const char *allocation = strstr(event, allocation_key);
    const char *quantity = strstr(event, quantity_key);

    if(!allocation || !quantity || allocation > event_end || quantity > event_end)
      continue;

    uint32_t allocation_id = strtoul(allocation + strlen(allocation_key), nullptr, 10);
    int32_t centiliters = parse_centiliters(quantity + strlen(quantity_key));

    if(allocation_id > 0 && centiliters > 0)
      confirm_consumption(allocation_id, centiliters);
  }
}

/**
 * Los identificadores numéricos se comparan por valor ("12345" y "0000012345"
 * son el mismo tag), como en el simulador; los demás, como texto sin distinguir
 * mayúsculas.
 */
bool same_tag(const char *p_tag_a, const char *p_tag_b)
{
  char *end_a = nullptr;
  char *end_b = nullptr;
  bool numeric_a = isdigit((unsigned char)p_tag_a[0]);
  bool numeric_b = isdigit((unsigned char)p_tag_b[0]);
  unsigned long long value_a = numeric_a ? strtoull(p_tag_a, &end_a, 10) : 0;
  unsigned long long value_b = numeric_b ? strtoull(p_tag_b, &end_b, 10) : 0;

  if(numeric_a && numeric_b && *end_a == '\0' && *end_b == '\0')
    return value_a == value_b;

  return strcasecmp(p_tag_a, p_tag_b) == 0;
}

const char *user_name_by_id(int p_user_id)
{
  for(int i = 0; i < number_of_users; i++)
  {
    if(user_ids[i] == p_user_id)
      return user_names[i];
  }

  return "";
}

/**
 * @brief Construye la cadena de despacho para el ticket.
 * 
 * Esta función se encarga de crear la cadena que será impresa en el ticket de despacho,
 * incluyendo todos los datos relevantes del mismo como fecha, hora, litros despachados,
 * precio, entre otros.
 * 
 * @param p_dispatch_str  Puntero a la cadena de despacho a construir.
 * @param p_liters        Volumen de litros despachados.
 */
void build_dispatch_string(char p_dispatch_str[160], float p_liters)
{
  float total_amount = p_liters * price;
  float IVA = total_amount * 0.16f;
  float total = total_amount + IVA;

  uint8_t year = rtc_data[RTC_YEAR_INDEX];
  uint8_t month = rtc_data[RTC_MONTH_INDEX];
  uint8_t day = rtc_data[RTC_DAY_INDEX];
  uint8_t hour = rtc_data[RTC_HOUR_INDEX];
  uint8_t minute = rtc_data[RTC_MINUTE_INDEX];
  uint8_t seconds = rtc_data[RTC_SECOND_INDEX];
  uint16_t int_liters = (uint16_t)p_liters;
  uint16_t dec_liters = (uint16_t)((p_liters - int_liters) * 1000);
  uint16_t int_iva = (uint16_t)IVA;
  uint16_t dec_iva = (uint16_t)((IVA - int_iva) * 1000);
  uint16_t int_price = (uint16_t)price;
  uint16_t dec_price = (uint16_t)((price - int_price) * 1000);
  uint16_t int_total_amount = (uint16_t)total_amount;
  uint16_t dec_total_amount = (uint16_t)((total_amount - int_total_amount) * 1000);
  uint16_t int_total = (uint16_t)total;
  uint16_t dec_total = (uint16_t)((total - int_total) * 1000);

  snprintf(p_dispatch_str, 160,"%u;%u;%u;0;%u;%u;%u;%u.%03u;%u.%03u;%u.%03u;%u.%03u;%u.%03u;%u;%u!", 
                          year, month, day, hour, minute, seconds, int_liters, dec_liters, int_price, dec_price,
                          int_total_amount, dec_total_amount, int_iva, dec_iva, int_total, dec_total, ticket_number, user_ids[user_index]);

  p_dispatch_str[159] = '\0';
}

/**
 * @brief Verifica y borra despachos antiguos según la fecha.
 * 
 * Esta función se encarga de comprobar si el día actual es diferente al último día
 * con despachos registrados. Si es así, borra los despachos del día anterior y guarda
 * el último despacho como referencia.
 * 
 * @param init Indica si es una inicialización o una verificación normal.
 */
void check_dispatches(bool init)
{
  if(last_rtc_day != rtc_data[RTC_DAY_INDEX] && !init)
  {
    logger.logln("Borrando los despachos del día");
    char last_dispatch[128];

    // get_last_dispatch() regresa 1 solo si lo leyó; con -1/-2 se guardaba basura.
    if(get_last_dispatch(last_dispatch) == 1)
    {
      logger.debugln(last_dispatch);
      save_dispatch(last_dispatch, true);
    }
    else
      logger.logln("No se pudo guardar el despacho.");

    copy_backup(PARAMETERS_BACKUP_PATH, PARAMETERS_PATH);
    copy_backup(GITHUB_PARAMETERS_BACKUP_PATH, GITHUB_PARAMETERS_PATH);
    // copy_backup(destino, origen): respalda /usuarios.txt. Estaba invertido y cada
    // día restauraba el respaldo encima de la lista descargada.
    copy_backup(USERS_BACKUP_PATH, USERS_PATH);

    last_rtc_day = rtc_data[RTC_DAY_INDEX];
  }

  if(!init)
    return;
  
  int lines = get_number_of_lines(DISPATCHES_PATH);
  logger.debugln(lines);

  if(lines <= 0)
  {
    logger.logln("No hay despachos guardados.");
    return;
  }

  // dispatches[] tiene MAX_NUMBER_OF_DISPATCHES renglones: leer más lo desborda y
  // reescribir el archivo con solo los que caben perdería el resto. Se deja como
  // está; el cambio de día lo reduce al último despacho.
  if(lines > MAX_NUMBER_OF_DISPATCHES)
  {
    logger.logln("Hay mas despachos guardados de los que caben en memoria; no se depuran.");
    return;
  }

  logger.debugln("Borrando los despachos que no son del día...");

  if(!get_dispatches(dispatches, lines))
    return;

  // El registro empieza con "año;mes;día;" (build_dispatch_string): se compara ese
  // prefijo completo y no el texto en cualquier parte del renglón.
  char date[16] = "";
  snprintf(date, sizeof(date), "%u;%u;%u;", rtc_data[RTC_YEAR_INDEX], rtc_data[RTC_MONTH_INDEX], rtc_data[RTC_DAY_INDEX]);
  size_t date_length = strlen(date);

  int counter = 0;

  for(int i = 0; i < lines; i++)
  {
    if(strncmp(dispatches[i], date, date_length) != 0)
    {
      logger.debugln(dispatches[i]);
      counter++;
    }
  }

  logger.log("Despachos de otros dias: ");
  logger.logln(counter);

  if(counter == 0)
    return;

  if(counter >= lines)
  {
    char last_dispatch[128];

    if(get_last_dispatch(last_dispatch) == 1)
      save_dispatch(last_dispatch, true);

    return;
  }

  // Se conservan, en su orden, solo los del día. No basta con quedarse con los
  // últimos renglones: el archivo suele empezar con el último despacho del día
  // anterior (lo deja el cambio de día) y los de otro día no siempre van juntos.
  bool delete_dispatches = true;

  for(int i = 0; i < lines; i++)
  {
    if(strncmp(dispatches[i], date, date_length) == 0)
    {
      save_dispatch(dispatches[i], delete_dispatches);
      delete_dispatches = false;
    }
  }
}

void copy_backup(const char *p_main_path, const char *p_backup_path)
{
  // Abrir el destino con FILE_WRITE lo vacía, así que primero se confirma que el
  // origen existe: sin respaldo, restaurar /Parametros.txt lo dejaba vacío.
  File backup = SD.open(p_backup_path, FILE_READ);

  if(!backup)
  {
    logger.logln("No se pudo abrir el archivo.");
    return;
  }

  File main = SD.open(p_main_path, FILE_WRITE);

  if(!main)
  {
    logger.logln("No se pudo abrir el archivo.");
    return;
  }

  while(backup.available())
  {
    char c = backup.read();
    main.print(c);
    vTaskDelay(1 / portTICK_PERIOD_MS);
  }

  main.close();
  backup.close();
}

/**
 * @brief Construye la estructura del ticket a imprimir.
 * 
 * Esta función se encarga de llenar la estructura del ticket con los datos correspondientes
 * para su impresión, incluyendo la información del negocio, usuario, producto y los datos
 * del despacho.
 * 
 * @param p_ticket        Puntero a la estructura del ticket a llenar.
 * @param p_dispatch_str  Cadena con los datos del despacho.
 * @param p_rtc           Puntero a un arreglo con los datos del RTC.
 */
void build_ticket(ticket_struct *p_ticket, const char *p_dispatch_str, uint8_t *p_rtc)
{
  char dispatch_data[14][64] = { 0 };

  split_string(p_dispatch_str, dispatch_data, 14, ';');

  float float_data[5] = { 0 };

  for(int i = 0; i < 7; i++)
    p_rtc[i] = atoi(dispatch_data[i]);
      
  for(int i = 0; i < 5; i++)
    float_data[i] = atof(dispatch_data[i + 7]);

  uint32_t ticket_num = atoi(dispatch_data[12]);
  // El despacho guarda el id del usuario (build_dispatch_string), no su índice:
  // usarlo como índice tomaba otro usuario o leía fuera del arreglo.
  int user_id = atoi(dispatch_data[13]);

  p_ticket->business_name = strlen(business_name) > 2 ? business_name : nullptr;
  p_ticket->business_address = strlen(business_address) > 2 ? business_address : nullptr;
  p_ticket->business_area = strlen(business_area) > 2 ? business_area : nullptr;
  p_ticket->business_city = strlen(business_city) > 2 ? business_city : nullptr;
  p_ticket->business_state = strlen(business_state) > 2 ? business_state : nullptr;
  p_ticket->business_postal_code = strlen(business_postal_code) > 2 ? business_postal_code : nullptr;
  p_ticket->business_RFC = strlen(business_RFC) > 2 ? business_RFC : nullptr;
  p_ticket->user_name = user_name_by_id(user_id);
  p_ticket->product = &product[0];
  p_ticket->rtc_array = p_rtc;
  p_ticket->liters = float_data[0];
  p_ticket->price = float_data[1];
  p_ticket->total_amount = float_data[2];
  p_ticket->IVA = float_data[3];
  p_ticket->total = float_data[4];
  p_ticket->ticket_number = ticket_num;
}

/**
 * @brief Configura los pines de entrada/salida del sistema.
 * 
 * Esta función se encarga de inicializar y configurar los pines utilizados por el sistema
 * para el correcto funcionamiento de los periféricos y sensores conectados.
 */
void config_io_pins()
{
  pinMode(CALIBRATION_PIN, INPUT);
  pinMode(CABINET_PIN, INPUT);
  pinMode(RELAY_PIN_1, OUTPUT);
  pinMode(RELAY_PIN_2, OUTPUT);
  pinMode(RELAY_PIN_3, OUTPUT);

  uint8_t relay_states[3] = { RELAY_OFF, RELAY_OFF, RELAY_OFF };
  relay_control(relay_states);
}

/**
 * @brief Configura el logger del sistema.
 * 
 * Esta función se encarga de inicializar el logger del sistema, configurando el uso de
 * la tarjeta SD para el almacenamiento de logs si está disponible.
 */
void config_logger()
{
  #ifndef debug_mode
    logger.set_rtc(log_rtc);
  #endif

  unsigned long time = millis();
  bool sd_mounted = false;
  while(!sd_mounted && millis() - time < 10000)
    sd_mounted = SD.begin(CS_SD_CARD);

  if(!sd_mounted)
  {
    SD.end();
    vTaskDelay(200 / portTICK_PERIOD_MS);
    SPI.end();
    vTaskDelay(200 / portTICK_PERIOD_MS);
    // Con los pines de la placa: SPI.begin() sin argumentos toma los de fábrica del ESP32
    // (SCK 18, MISO 19, MOSI 23), que aquí son el relé 2, el relé 1 y el SCL del I2C. Sin
    // SD el relé 2 quedaba encendido (SCK en reposo es LOW) y la pantalla dejaba de responder.
    SPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI);
    vTaskDelay(200 / portTICK_PERIOD_MS);
    SD.begin(CS_SD_CARD);
  }
  else
    #ifdef debug_mode
      logger.begin();
    #else
      logger.begin(false);
    #endif
}

/**
 * @brief Configura la conexión Ethernet del dispositivo.
 * 
 * Esta función se encarga de inicializar y configurar la conexión Ethernet, estableciendo
 * una dirección IP estática y los parámetros de red necesarios para la comunicación.
 */
void config_ethernet()
{
  Ethernet.init(CS_W5500);

  // MAC de Ethernet de fábrica del ESP32: única por equipo y con el OUI de Espressif (el EMAC
  // interno no se usa). Antes todos los equipos usaban DE:AD:BE:EF:FE:ED, la del ejemplo de
  // Arduino: dos en la misma red recibían la misma IP del DHCP y se quitaban el tráfico.
  if(esp_read_mac(ethernet_mac_address, ESP_MAC_ETH) != ESP_OK)
    logger.logln("No se pudo leer la MAC de Ethernet del ESP32; se usa la fija.");

  char mac_text[18];
  snprintf(mac_text, sizeof(mac_text), "%02X:%02X:%02X:%02X:%02X:%02X",
           ethernet_mac_address[0], ethernet_mac_address[1], ethernet_mac_address[2],
           ethernet_mac_address[3], ethernet_mac_address[4], ethernet_mac_address[5]);

  logger.log("MAC Ethernet: ");
  logger.logln(mac_text);

  if(Ethernet.linkStatus() != LinkON)
  {
    logger.logln("Cable Ethernet no detectado.");
    return;
  }

  if(!start_ethernet())
    logger.logln("No se pudo configurar DHCP.");
}

/// Ya se registró que el DHCP falla: se vuelve a registrar al obtener IP o al desconectar el cable.
static bool dhcp_failure_logged = false;
/// Ya hubo un intento de DHCP; con last_dhcp_millis limitan los intentos de las dos tareas.
static bool dhcp_attempted = false;
/// millis() del último intento de DHCP.
static unsigned long last_dhcp_millis = 0;
/// millis() de la última llamada a Ethernet.maintain().
static unsigned long last_maintain_millis = 0;
/// Espera hasta la siguiente llamada a Ethernet.maintain().
static unsigned long maintain_interval = ETHERNET_MAINTAIN_INTERVAL_MS;
/// Ya se registró que la renovación de la IP falla.
static bool maintain_failure_logged = false;

// Resultados de Ethernet.maintain() (DHCP_CHECK_* de Dhcp.h de la librería). Ese archivo no
// se incluye: sus macros (DHCP_REQUEST, DHCP_ACK...) chocan con las de lwIP.
static constexpr int MAINTAIN_RENEW_FAIL = 1;
static constexpr int MAINTAIN_RENEW_OK = 2;
static constexpr int MAINTAIN_REBIND_FAIL = 3;
static constexpr int MAINTAIN_REBIND_OK = 4;

static bool start_ethernet()
{
  ethernet_begin = Ethernet.begin(ethernet_mac_address, ETHERNET_DHCP_TIMEOUT_MS, ETHERNET_DHCP_RESPONSE_TIMEOUT_MS) != 0;
  dhcp_attempted = true;
  last_dhcp_millis = millis();

  if(!ethernet_begin)
  {
    ethernet_ip = IPAddress(0, 0, 0, 0);
    return false;
  }

  ethernet_ip = Ethernet.localIP();
  last_maintain_millis = millis();
  maintain_interval = ETHERNET_MAINTAIN_INTERVAL_MS;
  maintain_failure_logged = false;
  dhcp_failure_logged = false;

  logger.log("Ethernet con IP ");
  logger.log(ethernet_ip);
  logger.log(", mascara ");
  logger.log(Ethernet.subnetMask());
  logger.log(", puerta de enlace ");
  logger.log(Ethernet.gatewayIP());
  logger.log(", DNS ");
  logger.logln(Ethernet.dnsServerIP());

  return true;
}

/**
 * @brief Suelta los sockets del W5500 que tenían los clientes HTTP y Socket.IO. Con http_mutex tomado.
 *
 * La librería da a cada conexión nueva el primer socket cerrado. Tras reiniciar el W5500 o
 * perder el enlace, un cliente que conservara el índice de su socket podía leer la conexión de
 * otro (Socket.IO se quedaría con la respuesta de un POST). Socket.IO lo nota en su siguiente
 * lectura y se reconecta.
 */
static void drop_client_sockets()
{
  if(http_client)
    http_client->client_stop();

  if(websocket_client)
    websocket_client->client_stop();
}

static void reset_ethernet_module(const char *p_reason)
{
  logger.log("Se reinicia el modulo Ethernet (W5500) y se pide IP de nuevo: ");
  logger.logln(p_reason);

  // Reinicio por software (bit RST del registro MR): el pin RST del módulo no llega al ESP32.
  // Deja los registros como al encender; sin ETHERNET_LARGE_BUFFERS la librería usa esos mismos
  // valores, y Ethernet.begin() vuelve a escribir la MAC y la IP.
  SPI.beginTransaction(SPI_ETHERNET_SETTINGS);
  W5100.writeMR(0x80);
  SPI.endTransaction();

  bool reset_done = false;

  for(int i = 0; i < 20 && !reset_done; i++)
  {
    vTaskDelay(1 / portTICK_PERIOD_MS);
    SPI.beginTransaction(SPI_ETHERNET_SETTINGS);
    reset_done = W5100.readMR() == 0;
    SPI.endTransaction();
  }

  if(!reset_done)
    logger.logln("El W5500 no confirmo su reinicio.");

  ethernet_begin = false;
  drop_client_sockets();

  if(!start_ethernet())
  {
    logger.logln("No se pudo obtener IP tras reiniciar el W5500; se reintenta cada minuto.");
    dhcp_failure_logged = true;
  }
}

/**
 * @brief Renueva la IP con el servidor DHCP cuando toca (Ethernet.maintain()). Con http_mutex tomado.
 *
 * Antes no se renovaba nunca: al vencer, el router podía dar la IP a otro aparato.
 */
static void maintain_dhcp_lease()
{
  if(millis() - last_maintain_millis < maintain_interval)
    return;

  int result = Ethernet.maintain();
  last_maintain_millis = millis();

  if(result == MAINTAIN_RENEW_OK || result == MAINTAIN_REBIND_OK)
  {
    IPAddress ip = Ethernet.localIP();

    if((uint32_t)ip != (uint32_t)ethernet_ip)
    {
      logger.log("El DHCP asigno otra IP: ");
      logger.logln(ip);
    }
    else if(maintain_failure_logged)
      logger.logln("El DHCP volvio a renovar la IP.");
    else
      logger.debugln("IP renovada con el DHCP.");

    ethernet_ip = ip;
    maintain_interval = ETHERNET_MAINTAIN_INTERVAL_MS;
    maintain_failure_logged = false;
  }
  else if(result == MAINTAIN_RENEW_FAIL || result == MAINTAIN_REBIND_FAIL)
  {
    // La librería deja la IP actual en el W5500: se sigue usando mientras funcione. Cada
    // intento tarda hasta ETHERNET_DHCP_TIMEOUT_MS con http_mutex tomado: se espacian.
    if(!maintain_failure_logged)
    {
      logger.log("No se pudo renovar la IP con el DHCP; se sigue usando la actual y se reintenta cada ");
      logger.log(ETHERNET_MAINTAIN_RETRY_MS / 60000UL);
      logger.logln(" min.");
      maintain_failure_logged = true;
    }

    maintain_interval = ETHERNET_MAINTAIN_RETRY_MS;
  }
}

/** @brief Termina la racha de peticiones sin respuesta de la plataforma. Con http_mutex tomado. */
static void clear_platform_failures()
{
  platform_fail_count = 0;
  network_reinit_done = false;
  network_restart_logged = false;
}

static void note_platform_result(int p_code)
{
  // Cualquier respuesta HTTP (también 401 o 500) prueba que hay red hasta la plataforma.
  if(p_code >= 100)
  {
    if(platform_fail_count > 0)
    {
      // En la SD solo si ya se había hecho algo: una falla suelta ya la registra el cliente HTTP.
      if(network_reinit_done)
      {
        logger.log("La plataforma vuelve a responder tras ");
        logger.log((millis() - platform_fail_since) / 60000UL);
        logger.logln(" min sin respuesta.");
      }
      else
        logger.debugln("La plataforma vuelve a responder.");
    }

    clear_platform_failures();
    network_restart_count = 0;
    return;
  }

  // Sin servidor configurado no es una falla de la red.
  if(p_code == HTTP_ERROR_NO_DEFINED_SERVER)
    return;

  if(platform_fail_count == 0)
    platform_fail_since = millis();

  platform_fail_count++;
}

void check_platform_reachability()
{
  if(platform_fail_count == 0)
    return;

  unsigned long now = millis();
  unsigned long failing_ms = now - platform_fail_since;

  // 1) Con IP pero sin respuesta: se reinicia el W5500 y se pide IP de nuevo, y se repite con
  //    la misma espera. Sin IP, check_ethernet_link() ya reintenta el DHCP cada minuto.
  if(ethernet_begin && platform_fail_count >= NETWORK_MIN_FAILURES && failing_ms >= NETWORK_REINIT_AFTER_MS &&
     (!network_reinit_done || now - network_reinit_millis >= NETWORK_REINIT_AFTER_MS))
  {
    char reason[96];
    snprintf(reason, sizeof(reason), "la plataforma no responde desde hace %lu min (%lu intentos)",
             failing_ms / 60000UL, (unsigned long)platform_fail_count);

    reset_ethernet_module(reason);
    network_reinit_done = true;
    network_reinit_millis = millis();
    return;
  }

  // 2) Ya con el W5500 reiniciado, si sigue sin respuesta se reinicia el equipo. Cada reinicio
  //    seguido sin respuesta duplica la espera: con el servidor caído no se reinicia cada 30 min.
  if(!network_reinit_done)
    return;

  uint8_t shift = network_restart_count < NETWORK_RESTART_MAX_SHIFT ? network_restart_count : NETWORK_RESTART_MAX_SHIFT;

  if(failing_ms < (NETWORK_RESTART_AFTER_MS << shift))
    return;

  if(!network_restart_logged)
  {
    logger.log("La plataforma no responde desde hace ");
    logger.log(failing_ms / 60000UL);
    logger.logln(" min: se reinicia el equipo en cuanto este en reposo.");
    network_restart_logged = true;
  }

  // En reposo: pantalla de bloqueo, sin despacho, calibración, impresión ni firmware pendiente,
  // y sin eventos ni escrituras a la SD en cola. Se hace aquí y no en Screen_Task porque esta
  // tarea no tiene ningún evento a medias: check_events() termina de enviarlo o guardarlo.
  bool idle = screen != nullptr && screen->get_screen_state() == INITIAL_SCREEN_STATE &&
              !dispatching && !calibrating && !printing && !pending_print &&
              !trigger_fw_update[0] && !trigger_fw_update[1] && !trigger_fw_update[2] &&
              uxQueueMessagesWaiting(Event_Queue) == 0 && uxQueueMessagesWaiting(SD_Write_Queue) == 0;

  if(!idle)
    return;

  network_restart_magic = NETWORK_RESTART_MAGIC;

  if(network_restart_count < UINT8_MAX)
    network_restart_count++;

  logger.log("Reiniciando el equipo por falta de respuesta de la plataforma (reinicio ");
  logger.log((unsigned int)network_restart_count);
  logger.logln(" seguido).");

  // Igual que check_reset(): sin cortar a la mitad un cambio de /Eventos.txt.
  lock_events_file(EVENTS_RESTART_WAIT_MS);
  ESP.restart();
}

/**
 * @brief Verifica el enlace Ethernet, la IP del W5500 y la renovación DHCP.
 *
 * - Sin enlace: se marca la red como caída.
 * - Con IP: si el W5500 ya no tiene la IP que dio el DHCP (se reinició o perdió su
 *   configuración), se reinicia y se pide IP de nuevo; si la tiene, se renueva cuando toca.
 * - Sin IP: se pide por DHCP, como máximo cada ETHERNET_DHCP_RETRY_MS.
 *
 * Se llama con http_mutex tomado, desde HTTP_Task y (sin IP) desde Websocket_Task.
 *
 * @return true  Si hay enlace e IP.
 * @return false Si no hay cable o no hay IP.
 */
bool check_ethernet_link()
{
  if(Ethernet.linkStatus() != LinkON)
  {
    if(ethernet_begin)
    {
      logger.logln("Cable Ethernet desconectado.");
      drop_client_sockets();
    }

    ethernet_begin = false;
    dhcp_failure_logged = false;

    // Al volver el cable se pide IP de nuevo: lo que no respondió antes ya no cuenta.
    clear_platform_failures();
    return false;
  }

  if(ethernet_begin)
  {
    // localIP() lee el registro del chip. Si el W5500 se reinició (p. ej. por una baja de
    // voltaje) queda en 0.0.0.0 y el enlace vuelve en segundos: antes no se notaba y ninguna
    // conexión salía hasta reiniciar el equipo.
    IPAddress chip_ip = Ethernet.localIP();

    if((uint32_t)chip_ip != (uint32_t)ethernet_ip)
    {
      logger.log("El W5500 perdio su configuracion: IP leida ");
      logger.log(chip_ip);
      logger.log(", asignada ");
      logger.logln(ethernet_ip);

      reset_ethernet_module("IP del W5500 perdida");
      return ethernet_begin;
    }

    maintain_dhcp_lease();
    return true;
  }

  // Sin IP: un intento cada ETHERNET_DHCP_RETRY_MS aunque lo pidan las dos tareas. En la SD
  // solo queda el primer intento fallido, hasta que se asigna IP o se desconecta el cable.
  if(dhcp_attempted && millis() - last_dhcp_millis < ETHERNET_DHCP_RETRY_MS)
    return false;

  if(!dhcp_failure_logged)
    logger.logln("Cable Ethernet detectado. Configurando DHCP...");
  else
    logger.debugln("Reintentando DHCP...");

  if(!start_ethernet() && !dhcp_failure_logged)
  {
    logger.logln("No se pudo configurar DHCP; se reintenta cada minuto.");
    dhcp_failure_logged = true;
  }

  return ethernet_begin;
}

/**
 * @brief Configura las tareas del sistema.
 *
 * Esta función se encarga de crear y configurar las tareas que serán ejecutadas en
 * paralelo por el sistema, asignando los recursos y prioridades necesarias para su
 * correcto funcionamiento.
 */
void config_tasks()
{
  http_mutex = xSemaphoreCreateMutex();
  screen_mutex = xSemaphoreCreateMutex();
  i2c_mutex = xSemaphoreCreateMutex();
  lists_mutex = xSemaphoreCreateMutex();
  init_events_file();

  Relay_Queue = xQueueCreate(5, 3);
  Event_Queue = xQueueCreate(10, sizeof(json_event_struct));
  Update_Queue = xQueueCreate(5, sizeof(json_update_struct));
  SD_Write_Queue = xQueueCreate(10, sizeof(sd_info_struct));
  SD_Read_Queue = xQueueCreate(5, sizeof(sd_info_struct));
  SD_Read_Flag_Queue = xQueueCreate(3, sizeof(bool));

  suspend_task_group = xEventGroupCreate();

  xTaskCreatePinnedToCore(Screen_Task, "Screen", 18432, NULL, 3, &Screen_Task_Handle, 1);
 
  xSemaphoreTake(screen_mutex, portMAX_DELAY);
  xTaskCreatePinnedToCore(General_Task, "General", 11264, NULL, 2, &General_Task_Handle, 0);
  xTaskCreatePinnedToCore(HTTP_Task, "HTTP", 20480, NULL, 3, &HTTP_Task_Handle, 0);
  xTaskCreatePinnedToCore(Websocket_Task, "Websocket", 16384, NULL, 3, &Websocket_Task_Handle, 0);
  xSemaphoreGive(screen_mutex);
}

/*Funciones callback para lectura de datos por medio de websockets*/
/**
 * @brief Actualiza los datos de un usuario en el sistema.
 * 
 * Esta función es llamada cuando se recibe un mensaje por WebSocket con los nuevos
 * datos de un usuario. Actualiza la contraseña y nombre del usuario en los parámetros
 * del sistema.
 * 
 * @param p_payload Puntero a la carga útil del mensaje WebSocket con los datos del usuario.
 */
void update_user(const char *p_payload)
{
  char keys[4][32] = { 0 };
  char values[4][32] = { 0 };

  parse_json(p_payload, keys, values, 4);

  char str_user_id[32] = "";
  char first_name[32] = "";
  char last_name[32] = "";
  char password[32] = "";

  get_json_key_value(keys, values, "id", str_user_id, 4);
  get_json_key_value(keys, values, "clave", password, 4);
  get_json_key_value(keys, values, "nombre", first_name, 4);
  get_json_key_value(keys, values, "apellido", last_name, 4);
  int user_id = atoi(str_user_id);
  logger.log("Actualizacion de usuario desde la plataforma: ");
  logger.logln(str_user_id);

  if(user_id == 0 || password[0] == '\0' || strlen(password) > USER_PSWD_SIZE - 1)
  {
    logger.logln("Actualizacion de usuario ignorada: falta el id o la clave no es de 1 a 4 digitos.");
    return;
  }

  // Se actualiza la última lista (no la de la sesión en curso): se aplica en el
  // siguiente inicio de sesión y se reescribe completa en la SD. Antes el usuario
  // nuevo no se agregaba al archivo, porque save_parameter() solo reemplaza
  // líneas existentes, y el cambio no se usaba hasta reiniciar.
  xSemaphoreTake(lists_mutex, portMAX_DELAY);

  int index = -1;

  for(int i = 0; i < latest_users_count; i++)
  {
    if(latest_users[i].id == user_id)
    {
      index = i;
      break;
    }
  }

  if(index < 0 && latest_users_count < MAX_NUMBER_OF_USERS)
    index = latest_users_count++;

  if(index >= 0)
  {
    user_record *record = &latest_users[index];
    record->id = user_id;
    strncpy(record->password, password, sizeof(record->password));
    record->password[sizeof(record->password) - 1] = '\0';
    snprintf(record->name, sizeof(record->name), "%s %s", first_name, last_name);

    for(char *c = record->name; *c; c++)
      if(*c == ',')
        *c = ' ';

    users_update_pending = true;
  }

  xSemaphoreGive(lists_mutex);

  if(index < 0)
  {
    logger.logln("No cabe el usuario nuevo: la lista de usuarios esta llena.");
    return;
  }

  build_sd_info(USERS_PATH, "", SAVE_USERS_LIST);
}

/**
 * @brief Actualiza el precio de un producto en el sistema.
 * 
 * Esta función es llamada cuando se recibe un mensaje por WebSocket con el nuevo
 * precio de un producto. Actualiza el precio en los parámetros del sistema y en la
 * pantalla del dispensador.
 * 
 * @param p_payload Puntero a la carga útil del mensaje WebSocket con los datos del producto.
 */
void update_product(const char *p_payload)
{
  char keys[3][32] = { 0 };
  char values[3][32] = { 0 };

  parse_json(p_payload, keys, values, 3);

  char str_price[32] = "";
  char str_product[32] = "";
  char str_product_id[32] = "";

  bool has_price = get_json_key_value(keys, values, "precio", str_price, 3);
  bool has_product = get_json_key_value(keys, values, "nombre", str_product, 3);
  bool has_product_id = get_json_key_value(keys, values, "id", str_product_id, 3);

  if(!has_price && !has_product && !has_product_id)
  {
    logger.logln("Actualizacion de producto ignorada: el evento no trae precio, nombre ni id.");
    return;
  }

  if(has_price)
  {
    price = atof(str_price);
    screen->set_price(price);
  }

  if(has_product)
    strncpy(product, (const char *)str_product, sizeof(product));

  // Solo se guarda lo que vino: antes un campo que faltaba se escribía vacío en /Parametros.txt.
  uint8_t param_pos[3] = {  PRODUCT_POS, PRICE_POS, PRODUCT_ID_POS };
  const char *params[3] = { (const char *)str_product, (const char *)str_price, (const char *)str_product_id };
  const bool received[3] = { has_product, has_price, has_product_id };

  for(int i = 0; i < 3; i++)
  {
    if(received[i])
      build_sd_info(PARAMETERS_PATH, params[i], SAVE_GENERAL_PARAMETER, param_pos[i]);
  }
}

/**
 * @brief Convierte la hora del DS3231 (rtc_data) a UNIX epoch.
 *
 * Sin TZ configurada, mktime() interpreta la hora como UTC. El desfase con la hora
 * local (unas horas) no importa para revisar la vigencia de un certificado.
 *
 * @return Segundos desde 1970, o 0 si el RTC no tiene una hora válida.
 */
static uint32_t rtc_epoch()
{
  struct tm t = {};
  t.tm_year = 100 + rtc_data[RTC_YEAR_INDEX];   // El DS3231 guarda el año en dos dígitos (20yy).
  t.tm_mon = rtc_data[RTC_MONTH_INDEX] - 1;
  t.tm_mday = rtc_data[RTC_DAY_INDEX];
  t.tm_hour = rtc_data[RTC_HOUR_INDEX];
  t.tm_min = rtc_data[RTC_MINUTE_INDEX];
  t.tm_sec = rtc_data[RTC_SECOND_INDEX];

  time_t epoch = mktime(&t);

  if(epoch < (time_t)ESP_SSLCLIENT_VALID_TIMESTAMP)
    return 0;

  return (uint32_t)epoch;
}

/**
 * @brief Prepara http_client para una petición a la API de GitHub.
 *
 * Usa las raíces de GitHub (no el certificado de la plataforma) y la hora del RTC
 * para validar el certificado. Requiere http_mutex tomado y siempre debe cerrarse
 * con end_github_request(), aunque regrese false.
 *
 * @param p_auth_value  Buffer para el header Authorization; debe existir hasta terminar la petición.
 * @param p_auth_size   Tamaño de p_auth_value.
 * @return false si el RTC no tiene una hora válida (sin ella no se puede validar el certificado).
 */
static bool begin_github_request(char *p_auth_value, size_t p_auth_size)
{
  uint32_t now = rtc_epoch();

  if(now == 0)
  {
    logger.logln("RTC sin hora valida: no se puede validar el certificado de GitHub.");
    return false;
  }

  snprintf(p_auth_value, p_auth_size, "Bearer %s", github_token);

  http_client->set_server(github_api_host);
  http_client->set_port(443);
  http_client->set_secure(true);
  http_client->set_certificate(GITHUB_CA_BUNDLE);
  http_client->set_x509_time(now);
  http_client->set_header("Host", github_api_host, 0);
  http_client->set_header("Accept", "application/vnd.github.raw", 1);
  http_client->set_header("Authorization", (const char *)p_auth_value, 2);
  http_client->set_header("User-Agent", "desarrolloidt", 3);
  http_client->set_header("X-GitHub-Api-Version", "2022-11-28", 4);

  return true;
}

/**
 * @brief Regresa http_client a la configuración de la plataforma después de una petición a GitHub.
 *
 * Requiere http_mutex tomado. Las funciones de la plataforma fijan servidor, puerto y
 * headers en cada petición, pero el certificado solo se fija al iniciar HTTP_Task.
 */
static void end_github_request()
{
  http_client->flush_headers();
  http_client->set_certificate(ca_cert[0] != '\0' ? ca_cert : nullptr);
  http_client->set_x509_time(0);
}

/**
 * @brief Arma el endpoint de la API de GitHub para descargar el binario de un componente.
 *
 * @param p_endpoint    Buffer de salida.
 * @param p_size        Tamaño de p_endpoint.
 * @param p_component   0: ESP32, 1: display, 2: impresora.
 * @param p_version     Versión sin prefijo (p. ej. "1.1.0"); el tag es <prefijo><versión>.
 * @return false si el endpoint no cabe en el buffer.
 */
static bool build_firmware_endpoint(char *p_endpoint, size_t p_size, uint8_t p_component, const char *p_version)
{
  int written = snprintf(p_endpoint, p_size, "%s%s?ref=%s%s", branches_endpoint, firmwares_endpoints[p_component],
                         firmware_tag_prefixes[p_component], p_version);

  if(written < 0 || (size_t)written >= p_size)
  {
    logger.logln("El endpoint del firmware no cabe en el buffer.");
    return false;
  }

  return true;
}

/**
 * @brief Descarga un binario a un archivo temporal y, si llegó completo, lo deja en su ruta final.
 *
 * Así en /firmwares/ nunca queda un binario a medias: la recuperación de un ATmega sin app lo
 * flashearía, porque el CRC coincide con lo que se envía.
 * Requiere http_mutex tomado y la petición preparada con begin_github_request().
 *
 * @param p_final_path  Ruta final del binario (firmware_paths[]).
 * @param p_endpoint    Endpoint de la API de GitHub.
 * @return true si el binario quedó completo en p_final_path.
 */
static bool download_firmware_to(const char *p_final_path, const char *p_endpoint)
{
  SD.remove(fw_download_tmp_path);
  File file = SD.open(fw_download_tmp_path, FILE_WRITE);

  if(!file)
  {
    logger.logln("No se pudo abrir el archivo temporal de descarga.");
    send_update_state(false);
    return false;
  }

  bool downloaded = download_firmware(&file, p_endpoint);
  file.close();

  if(!downloaded)
  {
    SD.remove(fw_download_tmp_path);
    return false;
  }

  SD.remove(p_final_path);

  if(!SD.rename(fw_download_tmp_path, p_final_path))
  {
    logger.logln("No se pudo mover el firmware descargado a su ruta final.");
    return false;
  }

  return true;
}

/**
 * @brief Guarda en /github.txt la versión pendiente de un componente, una vez aplicada.
 * @param p_component 0: ESP32, 1: display, 2: impresora.
 */
static void commit_fw_version(uint8_t p_component)
{
  // Binario de recuperación (sin descarga): la versión instalada no cambia.
  if(pending_fw_versions[p_component][0] == '\0')
    return;

  uint8_t index = p_component + 1;
  strncpy(github_parameters[index], pending_fw_versions[p_component], github_param_sizes[index] - 1);
  github_parameters[index][github_param_sizes[index] - 1] = '\0';
  pending_fw_versions[p_component][0] = '\0';

  const char *param[1] = { github_parameters[index] };
  uint8_t pos = github_param_pos[index];
  save_parameter(GITHUB_PARAMETERS_PATH, param, &pos, 1);
}

/**
 * @brief Actualiza el firmware del dispositivo.
 *
 * Esta función es llamada cuando se recibe un mensaje por WebSocket con la versión
 * del firmware a actualizar. Descarga el firmware desde GitHub y lo guarda en la tarjeta SD.
 *
 * Se ejecuta como callback dentro de handle_message(), que ya tiene tomado http_mutex.
 * Por eso no lo toma: el mutex no es recursivo y tomarlo otra vez bloqueaba la tarea.
 *
 * \param p_payload Puntero a la carga útil del mensaje WebSocket con los datos del firmware.
 */
void update_firmware(const char *p_payload)
{
  // "version" puede venir en cualquiera de los primeros FIRMWARE_EVENT_PAIRS campos del
  // objeto; antes solo se leía el primero. Sin objeto o sin "version" se responde estado 0.
  constexpr size_t FIRMWARE_EVENT_PAIRS = 8;
  char keys[FIRMWARE_EVENT_PAIRS][32] = { 0 };
  char values[FIRMWARE_EVENT_PAIRS][32] = { 0 };

  parse_json(p_payload, keys, values, FIRMWARE_EVENT_PAIRS);

  char version[32] = "";
  get_json_key_value(keys, values, "version", version, FIRMWARE_EVENT_PAIRS);
  trim_trailing_whitespace(version);

  logger.log("Actualizacion de firmware solicitada: ");
  logger.logln(version);

  // La versión se guarda con el tamaño de current_esp32_fw_v: una más larga quedaría
  // truncada y nunca coincidiría con la publicada.
  if(version[0] == '\0' || strlen(version) >= sizeof(current_esp32_fw_v))
  {
    logger.logln("Version de firmware invalida.");
    send_update_state(false);
    return;
  }

  char endpoint[128] = "";

  if(!build_firmware_endpoint(endpoint, sizeof(endpoint), 0, version))
  {
    send_update_state(false);
    return;
  }

  logger.debugln(endpoint);

  char auth_value[sizeof("Bearer ") + GITHUB_TOKEN_SIZE] = "";
  bool ready = begin_github_request(auth_value, sizeof(auth_value));

  // Si la descarga falla, download_firmware() ya se lo reporta a la plataforma.
  bool downloaded = ready && download_firmware_to(ESP32_FW_PATH, endpoint);

  end_github_request();

  if(!ready)
    send_update_state(false);

  if(!downloaded)
    return;

  // La versión se guarda en /github.txt cuando se aplica (update_esp32()).
  strncpy(pending_fw_versions[0], (const char *)version, sizeof(pending_fw_versions[0]) - 1);
  pending_fw_versions[0][sizeof(pending_fw_versions[0]) - 1] = '\0';
  trigger_fw_update[0] = true;
}

void device_connected(const char *p_payload)
{

}

void allocation_updated(const char *p_payload)
{
  // Corre en Websocket_Task con http_mutex tomado: la descarga la hace HTTP_Task.
  limits_sync_requested = true;
}

void device_config_updated(const char *p_payload)
{
  // Como allocation_updated(): el payload viene vacío y la consulta la hace HTTP_Task.
  device_sync_requested = true;
}

void api_key_updated(const char *p_payload)
{
  // No se usa el parser global: HTTP_Task puede estar usándolo con otra respuesta.
  const char *value = strstr(p_payload, "\"apikey\"");
  value = value ? strchr(value + 8, ':') : nullptr;
  value = value ? strchr(value, '"') : nullptr;
  const char *end = value ? strchr(value + 1, '"') : nullptr;

  if(!value || !end)
  {
    logger.logln("Evento apiKey sin llave.");
    return;
  }

  value++;
  size_t length = end - value;

  // Formato <idCliente>:<apikey>, con la llave en hexadecimal.
  size_t digits = 0;

  while(digits < length && isdigit((unsigned char)value[digits]))
    digits++;

  bool valid = digits > 0 && digits < length && value[digits] == ':' && length - digits - 1 >= 16 && length < sizeof(api_key);

  for(size_t i = digits + 1; valid && i < length; i++)
    valid = isxdigit((unsigned char)value[i]);

  if(!valid)
  {
    logger.logln("Evento apiKey con una llave invalida: se ignora.");
    return;
  }

  // Corre con http_mutex tomado, y las peticiones leen api_key con el mismo mutex.
  // La misma llave que ya se usa: no se reescribe la SD.
  if(strlen(api_key) == length && memcmp(api_key, value, length) == 0)
  {
    logger.logln("Evento apiKey con la misma llave: no hay cambio.");
    return;
  }

  // Se usa desde ya, pero se guarda en la SD hasta que check_new_api_key() la compruebe con
  // la plataforma. Si llega otra antes de comprobarla, la anterior sigue siendo la última
  // que funcionó. Se acepta la de otro cliente: así se cambia un equipo de cliente.
  if(!api_key_check_pending)
  {
    strncpy(previous_api_key, api_key, sizeof(previous_api_key) - 1);
    previous_api_key[sizeof(previous_api_key) - 1] = '\0';
  }

  memcpy(api_key, value, length);
  api_key[length] = '\0';
  api_key_check_pending = true;

  logger.log("API key nueva recibida para el cliente ");
  logger.log(strtoul(api_key, nullptr, 10));
  logger.logln("; se comprueba antes de guardarla.");
}

/**
 * @brief Comprueba con la plataforma la API key que llegó por el evento apiKey.
 *
 * Corre en HTTP_Task, antes de enviar eventos. Se comprueba con la consulta del dispositivo,
 * que responde 200 con una llave válida; no con /api/asignaciones, que en producción responde
 * 401 aun con una llave válida.
 * - 2xx: la llave funciona y se guarda en /api-key.txt y en su respaldo.
 * - 401: la plataforma la rechaza; se vuelve a la anterior y la SD no se toca.
 * - Otro resultado (sin red, error del servidor): se reintenta cada API_KEY_CHECK_RETRY_MS.
 * Si el equipo se reinicia antes de comprobarla, arranca con la de la SD (la anterior).
 */
void check_new_api_key()
{
  static unsigned long last_check_millis = 0;
  static bool retrying = false;

  xSemaphoreTake(http_mutex, portMAX_DELAY);
  bool pending = api_key_check_pending;
  char checked_key[sizeof(api_key)];
  strcpy(checked_key, api_key);
  xSemaphoreGive(http_mutex);

  if(!pending || !ethernet_begin)
    return;

  if(retrying && millis() - last_check_millis < API_KEY_CHECK_RETRY_MS)
    return;

  char endpoint[96];
  snprintf(endpoint, sizeof(endpoint), "%s?identificador=%s&listado=true", device_endpoint, device_name);

  int status = 0;
  platform_get(endpoint, &status);
  last_check_millis = millis();

  xSemaphoreTake(http_mutex, portMAX_DELAY);

  // Llegó otra llave mientras se comprobaba esta: se comprueba esa en el siguiente ciclo.
  if(strcmp(api_key, checked_key) != 0)
  {
    xSemaphoreGive(http_mutex);
    retrying = false;
    return;
  }

  if(status / 100 == 2)
  {
    api_key_check_pending = false;
    previous_api_key[0] = '\0';

    // read_api_key() espera una sola línea terminada en salto de línea, y restaura el
    // respaldo si no la encuentra: se escriben los dos archivos.
    char line[sizeof(api_key) + 2];
    snprintf(line, sizeof(line), "%s\n", api_key);
    build_sd_info(API_KEY_PATH, line, SAVE_FILE);
    build_sd_info(API_KEY_BACKUP_PATH, line, SAVE_FILE);
    xSemaphoreGive(http_mutex);

    retrying = false;
    logger.log("API key nueva comprobada y guardada para el cliente ");
    logger.logln(strtoul(checked_key, nullptr, 10));
    return;
  }

  if(status == 401)
  {
    strcpy(api_key, previous_api_key);
    api_key_check_pending = false;
    previous_api_key[0] = '\0';
    xSemaphoreGive(http_mutex);

    retrying = false;
    logger.logln("La plataforma rechazo la API key nueva (401): se vuelve a la anterior.");
    return;
  }

  xSemaphoreGive(http_mutex);

  if(!retrying)
  {
    logger.log("No se pudo comprobar la API key nueva (codigo ");
    logger.log(status);
    logger.logln("); se reintenta cada minuto.");
  }

  retrying = true;
}

/**
 * @brief Lee y guarda el core dump del sistema en la tarjeta SD.
 * 
 * Esta función verifica si existe un core dump en la memoria flash del dispositivo. Si está disponible,
 * reserva memoria para leerlo, lo guarda en la tarjeta SD y posteriormente borra el core dump de la memoria flash.
 * Si no hay core dump o ocurre algún error durante el proceso, se registra el error en el logger.
 * 
 * Pasos principales:
 * - Obtiene la dirección y tamaño del core dump con `esp_core_dump_image_get`.
 * - Si existe, lee el contenido desde la memoria flash con `spi_flash_read`.
 * - Guarda el core dump en la tarjeta SD en el archivo definido por `CORE_DUMP_LOG_PATH`.
 * - Borra el core dump de la memoria flash con `esp_core_dump_image_erase`.
 * - Libera la memoria reservada.
 * 
 * Consideraciones:
 * - Si no se puede reservar memoria, abrir el archivo o leer el core dump, se registra el error y se aborta el proceso.
 * - El core dump se guarda omitiendo los primeros 20 bytes (cabecera).
 */
void read_core_dump()
{
  size_t address = 0;
  size_t size = 0;

  esp_err_t err = esp_core_dump_image_get(&address, &size);

  if(err != ESP_OK || size == 0)
  {
    logger.debugln("No hay core dump en la memoria flash.");

    return;
  }

  if(address == 0)  
  {
    logger.logln("No hay core dump disponible.");
    esp_core_dump_image_erase();
    return;
  }

  logger.logln("Core dump disponible:");
  logger.log("Direccion: "); 
  logger.logln(address, HEX);
  logger.log("Tamaño: ");
  logger.logln(size); 

  uint8_t *data = (uint8_t *)pvPortMalloc(size);
  if(data == nullptr)
  {
    logger.logln("No se pudo reservar memoria para el core dump.");
    return;
  }

  if(spi_flash_read(address, data, size) != ESP_OK)
  {
    logger.logln("No se pudo leer el core dump de la memoria flash.");
    free(data);
    return;
  }

  logger.logln("Guardando core dump en la tarjeta SD...");
  File coredump_file = SD.open(CORE_DUMP_LOG_PATH, FILE_WRITE); 
  if(!coredump_file)
  {
    logger.logln("No se pudo abrir el archivo de log para escribir el core dump.");
    vPortFree(data);
    return;
  }

  uint8_t *ptr = (uint8_t *)data + 20;
  size_t counter = size - 20;
  coredump_file.write(ptr, counter);

  coredump_file.close();
  logger.logln("Core dump guardado en la tarjeta SD.");

  vPortFree(data);

  if(esp_core_dump_image_erase() != ESP_OK)
    logger.logln("No se pudo borrar el core dump de la memoria flash.");
  else
    logger.logln("Core dump borrado de la memoria flash.");
}

/**
 * @brief Revisa que haya actualizaciones en Github.
 * 
 * Esta función se encarga de realizar una petición HTTP al servidor para obtener
 * las versiones disponibles y desacarga los firmware en caso de que haya una
 * actualización.
 */
void check_firmware_updates()
{
  uint8_t buffer[32] = { 0 };
  char auth_value[sizeof("Bearer ") + GITHUB_TOKEN_SIZE] = "";
  char endpoint[128] = "";

  snprintf(endpoint, sizeof(endpoint), "%s/versions.txt", branches_endpoint);
  logger.debugln(endpoint);

  xSemaphoreTake(http_mutex, portMAX_DELAY);

  if(!begin_github_request(auth_value, sizeof(auth_value)))
  {
    end_github_request();
    xSemaphoreGive(http_mutex);
    return;
  }

  http_client->set_endpoint(endpoint);
  int size = http_client->get_data_from_server(buffer, sizeof(buffer));

  if(size < 0)
  {
    logger.logln("No se pudo obtener información de Github.");
    end_github_request();
    xSemaphoreGive(http_mutex);
    return;
  }

  logger.log("versions.txt: ");
  logger.logln((const char *)buffer);

  char versions[3][STRING_BUFFER] = { 0 };
  bool downloaded[3] = { false, false, false };

  if(split_string((const char *)buffer, versions, 3, ';') < 3)
  {
    logger.logln("versions.txt no tiene el formato esp32;display;impresora.");
    end_github_request();
    xSemaphoreGive(http_mutex);
    return;
  }

  for(int i = 0; i < 3; i++)
  {
    // versions.txt puede terminar en salto de línea (\n o \r\n): sin recortarlo, la
    // versión nunca coincide y la URL de la impresora queda con un salto de línea.
    trim_trailing_whitespace(versions[i]);
    logger.debugln(versions[i]);

    if(versions[i][0] == '\0' || strlen(versions[i]) >= github_param_sizes[i + 1])
    {
      logger.logln("Version invalida en versions.txt.");
      continue;
    }

    // versions.txt ya quedó en el log: lo que está al día no se repite.
    if(strcmp((const char *)versions[i], github_parameters[i + 1]) == 0)
    {
      logger.debugln("No hay nueva version de firmware disponible.");
      continue;
    }

    if(!build_firmware_endpoint(endpoint, sizeof(endpoint), i, versions[i]))
      continue;

    // Ya descargada y esperando a que la pantalla esté en reposo para aplicarse.
    if(trigger_fw_update[i] && strcmp(pending_fw_versions[i], versions[i]) == 0)
    {
      logger.logln("La nueva version ya esta descargada, pendiente de aplicar.");
      continue;
    }

    logger.log("Se encontró nueva version de firmware: ");
    logger.logln(versions[i]);
    logger.logln("Descargando...");
    logger.debugln(endpoint);

    if(!download_firmware_to(firmware_paths[i], endpoint))
      continue;

    // La versión se guarda en /github.txt cuando se aplica (check_firmware_triggers()).
    strncpy(pending_fw_versions[i], (const char *)versions[i], sizeof(pending_fw_versions[i]) - 1);
    pending_fw_versions[i][sizeof(pending_fw_versions[i]) - 1] = '\0';
    downloaded[i] = true;
  }

  // Se agenda hasta terminar todas las descargas: Screen_Task aplica en cuanto ve el disparador,
  // y el ESP32 reinicia al actualizarse (cortaría la descarga de los demás).
  for(int i = 0; i < 3; i++)
  {
    if(downloaded[i])
      trigger_fw_update[i] = true;
  }

  end_github_request();

  xSemaphoreGive(http_mutex);
}

/**
 * @brief Suspende las tareas General, HTTP y WebSocket mientras Screen_Task flashea.
 *
 * Usan el I2C, la SD o el SPI. Cada tarea se suspende sola al ver TRIGGER_BIT; si alguna
 * no llega en 5 s, se sigue de todos modos (el I2C está protegido por i2c_mutex).
 */
static void suspend_tasks_for_flashing()
{
  xEventGroupSetBits(suspend_task_group, TRIGGER_BIT);
  xEventGroupWaitBits(suspend_task_group,
      GENERAL_TASK_BIT | WS_TASK_BIT | HTTP_TASK_BIT,
      pdFALSE, pdTRUE, pdMS_TO_TICKS(5000));
}

/** @brief Reanuda las tareas suspendidas por suspend_tasks_for_flashing(). */
static void resume_tasks_after_flashing()
{
  xEventGroupClearBits(suspend_task_group,
      TRIGGER_BIT | GENERAL_TASK_BIT | WS_TASK_BIT | HTTP_TASK_BIT);
  vTaskResume(General_Task_Handle);
  vTaskResume(HTTP_Task_Handle);
  vTaskResume(Websocket_Task_Handle);
}

/// Intentos de flasheo de un ATmega antes de dejarlo para la siguiente revisión.
static constexpr uint8_t ATMEGA_FLASH_ATTEMPTS = 3;

/// Máximo de recuperaciones por arranque, para no suspender las tareas sin fin si fallan.
static constexpr uint8_t ATMEGA_RECOVERY_LIMIT = 3;

/**
 * @brief Flashea un ATmega con el binario de la SD (con reintentos) y guarda su versión.
 * @param p_component 1: display, 2: impresora.
 */
static void apply_atmega_firmware(uint8_t p_component)
{
  I2C_Master_Device *device = p_component == 1 ? (I2C_Master_Device *)screen : (I2C_Master_Device *)printer;
  const char *name = p_component == 1 ? "del display" : "de la impresora";

  logger.log("Flasheando el controlador ");
  logger.logln(name);

  suspend_tasks_for_flashing();

  bool result = false;

  for(uint8_t attempt = 1; attempt <= ATMEGA_FLASH_ATTEMPTS && !result; attempt++)
  {
    logger.log("Intento ");
    logger.logln(attempt);
    result = burn_firmware(device, firmware_paths[p_component]);
  }

  if(result)
    commit_fw_version(p_component);

  if(result && p_component == 1)
  {
    // La app del display reinició: reenviar brillo y página sin esperar al refresco periódico.
    screen->set_brightness(screen->get_brightness());
    screen->request_pic_update();
  }

  logger.log("Resultado del flasheo ");
  logger.log(name);
  logger.logln(result ? ": OK" : ": FALLO (se reintenta en la siguiente revision)");

  resume_tasks_after_flashing();

  trigger_fw_update[p_component] = false;
}

/**
 * @brief Detecta un ATmega sin app y agenda su recuperación con el binario de la SD.
 *
 * Sin app (flasheo interrumpido, o bootloader recién grabado por ISP) el bootloader de
 * bootloader/ se queda esperando y responde BOOTLOADER_NO_APP_STATUS en dirección + 0x10.
 * Se revisa cada 60 s con la pantalla en reposo, hasta ATMEGA_RECOVERY_LIMIT veces por arranque.
 */
static void check_atmega_recovery()
{
  static unsigned long last_check = 0;
  static bool checked = false;
  static uint8_t recoveries = 0;
  /// Ya se registró que no hay binario: la revisión de cada minuto no lo repite.
  static bool missing_binary_logged[3] = { false, false, false };

  if(recoveries >= ATMEGA_RECOVERY_LIMIT || (checked && millis() - last_check < 60000))
    return;

  checked = true;
  last_check = millis();

  for(uint8_t component = 1; component <= 2; component++)
  {
    I2C_Master_Device *device = component == 1 ? (I2C_Master_Device *)screen : (I2C_Master_Device *)printer;
    const char *name = component == 1 ? "Display" : "Impresora";

    if(trigger_fw_update[component] || device->bootloader_status() != BOOTLOADER_NO_APP_STATUS)
      continue;

    if(!SD.exists(firmware_paths[component]))
    {
      if(!missing_binary_logged[component])
      {
        logger.log(name);
        logger.logln(" sin app y sin binario en la SD.");
        missing_binary_logged[component] = true;
      }

      continue;
    }

    missing_binary_logged[component] = false;
    logger.log(name);
    logger.logln(" sin app: se recupera con el binario de la SD.");
    trigger_fw_update[component] = true;
    recoveries++;
  }
}

/**
 * @brief Aplica el firmware descargado: display, impresora y, al final, el ESP32.
 *
 * Se llama desde Screen_Task solo con la pantalla en reposo (manage_screen()). La versión de
 * cada componente se guarda en /github.txt después de aplicarse (commit_fw_version()).
 */
void check_firmware_triggers()
{
  check_atmega_recovery();

  if(trigger_fw_update[1])
    apply_atmega_firmware(1);

  if(trigger_fw_update[2])
    apply_atmega_firmware(2);

  // El ESP32 al final: si sale bien, reinicia.
  if(trigger_fw_update[0])
  {
    logger.logln("Nuevo firmware encontrado para la ESP32.");
    logger.logln("Cargando...");
    File new_fw_file = SD.open(ESP32_FW_PATH);

    if(!new_fw_file)
    {
      logger.logln("No se encontró el archivo con el nuevo firmware.");
      trigger_fw_update[0] = false;
      return;
    }

    size_t file_size = new_fw_file.size();

    if(!update_esp32(&new_fw_file, file_size))
      resume_tasks_after_flashing();

    new_fw_file.close();
    trigger_fw_update[0] = false;
  }
}

bool download_firmware(File *p_file, const char *p_endpoint)
{
  http_client->set_endpoint(p_endpoint);
  int length = http_client->download_content(p_file);

  if(length < 1)
  {
    logger.logln("No se pudo descargar el firmware.");
    send_update_state(false);
    return false;
  }

  logger.log("Firmware descargado, tamaño: ");
  logger.logln(length);

  return true;
}

bool update_esp32(File *p_file, size_t p_file_size)
{
  // Antes se esperaba sin límite (portMAX_DELAY): si una tarea no llegaba a suspenderse,
  // Screen_Task se quedaba bloqueada.
  suspend_tasks_for_flashing();

  logger.logln("Inicializando la actualización...");

  if(!Update.begin(p_file_size))
  {
    send_update_state(false);
    logger.logln("Error al iniciar la actualización");
    return false;
  }

  uint8_t buffer[128] = { 0 };
  size_t count = 0;
  int len = 0;

  while((len = p_file->read(buffer, sizeof(buffer))) > 0)
  {
    if(Update.write(buffer, len) != len)
    {
      logger.logln("Error al escribir el firmware.");
      Update.abort();
      send_update_state(false);
      return false;
    }

    count += len;
  }

  p_file->close();

  if(Update.end(true))
  {
    // Antes de reportar: send_update_state() manda current_esp32_fw_v, que ya es la nueva.
    commit_fw_version(0);
    send_update_state(true);
    websocket_client->set_status_code(NORMAL_CLOSURE);
    websocket_client->send_close_message("reinicio");
    vTaskDelay(1000 / portTICK_PERIOD_MS);
    logger.logln("Firmware escrito correctamente.\r\nReiniciando ESP32...");
    SD.end();
    vTaskDelay(1000 / portTICK_PERIOD_MS);
    SPI.end();
    vTaskDelay(1000 / portTICK_PERIOD_MS);
    ESP.restart();
  }
  else
  {
    send_update_state(false);
    logger.logln("Error al finalizar la actualizacion.");
    logger.logln(Update.getError());
    
    return false;
  }

  return true;
}

bool burn_firmware(I2C_Master_Device *device, const char *p_path)
{
  File file = SD.open(p_path);

  if(!file)
  {
    logger.logln("No se pudo abrir el archivo de firmware del dispositivo.");
    return false;
  }

  size_t fw_size = file.size();

  return device->burn_firmware(&file, fw_size) == Device::NO_DEVICE_ERROR ? true : false;
}

void send_update_state(bool p_state)
{
  char payload[128] = "";
  snprintf(payload, sizeof(payload), "{\"identificador\":\"%s\",\"version\":\"%s\",\"estado\":%u}", mac_address, current_esp32_fw_v, p_state);
  websocket_client->send_event(socket_io_device_namespace, firmware_update_state_event, payload);

  if(p_state)
    websocket_client->send_close_message("reinicio");
}

/*Funciones constructoras*/
/**
 * @brief Construye el dispositivo LLS.
 * 
 * Esta función se encarga de crear y configurar el dispositivo LLS, estableciendo
 * los parámetros de comunicación y operación necesarios para su correcto funcionamiento.
 * 
 * @param p_builder Puntero al constructor del dispositivo LLS.
 * @return Device* Puntero al dispositivo LLS construido.
 */
Device *build_lls_device(Device_Builder *p_builder)
{
  lls_param_struct lls_device_params;
  lls_device_params.m_data_transmission_rate = 19200;
  lls_device_params.m_port = (Stream *)&Serial1;
  lls_device_params.m_rx_pin = LLS_RX_PIN;
  lls_device_params.m_tx_pin = LLS_TX_PIN;
  lls_device_params.m_periodic = false;
  lls_device_params.m_ascii = false;
  lls_device_params.m_timeout = 100;
    
  p_builder->set_device_parameters(&lls_device_params);
  return p_builder->get_device();
}

/**
 * @brief Construye el dispositivo de pantalla (Screen).
 * 
 * Esta función se encarga de crear y configurar el dispositivo de pantalla, estableciendo
 * los parámetros de comunicación y dirección I2C para su correcto funcionamiento.
 * 
 * @param p_builder Puntero al constructor del dispositivo de pantalla.
 * @return          Device* Puntero al dispositivo Screen construido.
 */
Device *build_screen_device(Device_Builder *p_builder)
{
  screen_param_struct screen_device_params;
  screen_device_params.m_port = (Stream *)&Wire;
  screen_device_params.m_address = DISPLAY_ADDR;

  p_builder->set_device_parameters(&screen_device_params);
  return p_builder->get_device();
}

/**
 * @brief Construye el dispositivo RFID MT124.
 * 
 * Esta función se encarga de crear y configurar el dispositivo MT124 para lectura de
 * etiquetas RFID, estableciendo los parámetros de comunicación necesarios.
 * 
 * @param p_builder Puntero al constructor del dispositivo MT124.
 * @return          Device* Puntero al dispositivo MT124 construido.
 */
Device *build_mt124_device(Device_Builder *p_builder)
{
  mt124_param_struct mt124_device_params;
  mt124_device_params.m_port = (Stream *)&Serial2;
  mt124_device_params.m_rx_pin = RFID_RX_PIN;
  mt124_device_params.m_tx_pin = RFID_TX_PIN;
  mt124_device_params.m_timeout = 100;

  p_builder->set_device_parameters(&mt124_device_params);
  return p_builder->get_device();
}

/**
 * @brief Construye el dispositivo de periféricos (Peripehals).
 * 
 * Esta función se encarga de crear y configurar el dispositivo de periféricos, en este
 * caso la impresora, estableciendo los parámetros de comunicación y dirección I2C.
 * 
 * @param p_builder Puntero al constructor del dispositivo de periféricos.
 * @return          Device* Puntero al dispositivo Peripehals construido.
 */
Device *build_peripehals_device(Device_Builder *p_builder)
{
  peripehals_param_struct params;

  params.m_address = PRINTER_ADDR;
  params.m_port = (Stream *)&Wire;
  strncpy(params.m_mac_address, printer_mac_address, sizeof(params.m_mac_address)); 
  params.m_mac_address[sizeof(params.m_mac_address) - 1] = '\0';
  p_builder->set_device_parameters(&params);
  return p_builder->get_device();
}

/**
 * @brief Construye el cliente Ethernet_HTTP.
 * 
 * Esta función se encarga de crear y configurar el cliente HTTP para la comunicación
 * con el servidor, estableciendo los parámetros necesarios como servidor, puerto y
 * encabezados personalizados.
 * 
 * @param p_builder Puntero al constructor del cliente HTTP.
 * @return          Global_Client* Puntero al cliente Ethernet_HTTP construido.
 */
Global_Client *build_http_client(Global_Client_Builder *p_builder)
{
  client_params params;
  params.m_server = (char *)&server[0];
  params.m_port = port;
  params.m_type = HTTP;

  p_builder->set_client_parameters(params);
  return p_builder->get_client();
}

/**
 * @brief Construye el cliente Ethernet_SocketIO.
 * 
 * Esta función se encarga de crear y configurar el cliente Ethernet_SocketIO para la comunicación
 * con el servidor, estableciendo los parámetros necesarios como servidor, puerto y
 * encabezados personalizados.
 * 
 * @param p_builder Puntero al constructor del cliente Ethernet_SocketIO.
 * @return          Global_Client* Puntero al cliente Ethernet_SocketIO construido.
 */
Global_Client *build_socketio_client(Global_Client_Builder *p_builder)
{
  client_params params;
  params.m_server = (char *)&server[0];
  params.m_port = port;
  params.m_type = SOCKET_IO;
  
  p_builder->set_client_parameters(params);
  return p_builder->get_client();
}