/**
 * \file    SD_Card.h
 * 
 * \brief   Archivo que contiene las funciones que se utilizan para manipular los archivos
 *          guardados en la tarjeta SD del proyecto como el de los parámetros, eventos,
 *          despachos, etc.
 */
#ifndef _SD_CARD_H
#define _SD_CARD_H

#include <Arduino.h>
#include <SD.h>
#include "Logger.h"
#include "Event_Scanner.h"

#define EVENTS_SCAN_LIMIT               8192    ///< Bytes de /Eventos.txt que revisa como máximo una lectura de eventos.
#define EVENTS_CHUNK_SIZE               512     ///< Bytes por lectura y escritura al leer o recortar /Eventos.txt.
#define EVENTS_LOCK_FOREVER             UINT32_MAX  ///< lock_events_file(): esperar el candado sin límite.

#define EVENTS_PATH                     "/Eventos.txt"             ///< Ruta de los eventos.
#define PARAMETERS_PATH                 "/Parametros.txt"          ///< Ruta de los parámetros.
#define DISPATCHES_PATH                 "/Despachos.txt"           ///< Ruta de los despachos.
#define GITHUB_PARAMETERS_PATH          "/github.txt"              ///< Ruta para los parametros de github.
#define API_KEY_PATH                    "/api-key.txt"             ///< Ruta para obtener la api key.
#define CA_CERT_PATH                    "/ca-cert.pem"             ///< Ruta para el certificado SSL raíz.
#define USERS_PATH                      "/usuarios.txt"            ///< Ruta para los usuarios.
#define TAGS_PATH                       "/tags.txt"                ///< Ruta para los tags registrados en la plataforma.
#define ALLOCATIONS_PATH                "/asignaciones.txt"        ///< Ruta para las asignaciones de litros de los tags con límite.
#define AFTERFLOW_PATH                  "/escurrimiento.txt"       ///< Ruta de los tiempos del escurrimiento (mínimo y sin pulsos, en ms).
#define TAG_VALIDATION_PATH             "/validar-tag.txt"         ///< Ruta de la validación del tag que mandó la plataforma (validarTag): 1 o 0.
#define EVENTS_TMP_PATH                 "/Eventos_tmp.txt"         ///< Ruta temporal de los eventos.
#define PARAMETERS_BACKUP_PATH          "/backups/Parametros.txt"  ///< Ruta para respaldo de los parametros.
#define DISPATCHES_BACKUP_PATH          "/backups/Despachos.txt"   ///< Ruta para respaldo de los despachos.
#define GITHUB_PARAMETERS_BACKUP_PATH   "/backups/github.txt"      ///< Ruta para respaldo de los parametros de github.
#define API_KEY_BACKUP_PATH             "/backups/api-key.txt"     ///< Ruta para respaldo de la api key;
#define USERS_BACKUP_PATH               "/backups/usuarios.txt"    ///< Ruta para respaldo de los usuarios.
#define EVENTS_BACKUP_PATH              "/backups/Eventos.txt"     ///< Ruta para respaldo de los eventos.
#define CORE_DUMP_LOG_PATH              "/coredump.elf"            ///< Ruta para el log del core dump.
#define ESP32_FW_PATH                   "/firmwares/firmware.bin"  ///< Ruta para el firmware de la ESP32. 
#define DISPLAY_FW_PATH                 "/firmwares/display.bin"   ///< Ruta para el firmware del controlador de la pantalla.
#define PRINTER_FW_PATH                 "/firmwares/printer.bin"   ///< Ruta para el firmware del controlador de la impresora.

/**
 * \enum    save_type_t
 * \brief   Tipos de datos que se pueden guardar en la tarjeta SD.
 */
typedef enum : uint8_t
{
    SAVE_EVENT,             ///< Guardar un evento.
    SAVE_DISPATCH,          ///< Guardar un despacho.
    SAVE_GENERAL_PARAMETER, ///< Guardar un parámetro general.
    SAVE_GITHUB_PARAMETER,  ///< Guardar un parámetro de GitHub.
    SAVE_API_KEY,           ///< Guardar la API key.
    SAVE_USER,              ///< Guardar un usuario.
    SAVE_USERS_LIST,        ///< Reescribir /usuarios.txt con la última lista de usuarios.
    SAVE_TAGS_LIST,         ///< Reescribir /tags.txt con la lista de tags.
    SAVE_FILE,              ///< Reescribir un archivo completo con el texto recibido.
    SAVE_ALLOCATIONS_LIST,  ///< Reescribir /asignaciones.txt con las asignaciones y su consumo local.
} save_type_t;

/**
 * \struct  sd_info_struct
 * \brief   Estructura con la información necesaria para una operación de guardado en la SD.
 */
struct sd_info_struct
{
    save_type_t save_type;  ///< Tipo de dato a guardar.
    uint8_t position;       ///< Posición del dato dentro del archivo.
    bool delete_info;       ///< Indica si se debe eliminar el contenido previo.
    char path[32];          ///< Ruta del archivo destino.
    char data[256];         ///< Datos a guardar.
};

/**
 * \brief           Función para guardar datos en un archivo eliminando los datos anteriores.
 * \param p_path    Ruta del archivo en dónde se guardarán los datos.
 * \param p_text    Datos que se quieren guardar.
 * \returns         true: Los datos fueron guardados de manera exitosa.
 *                  false: No se pudieron guardar los datos.
 */
bool write_to_file(const char *p_path, const char *p_text);

/**
 * \brief           Función para agregar datos a un archivo.
 * \param p_path    Ruta del archivo en dónde se agregarán los datos.
 * \param p_text    Datos que se quieren agregar.
 * \returns         true: Los datos se agregaron de manera exitosa.
 *                  false: Los datos no se pudieron agregar.
 */
bool append_to_file(const char *p_path, const char *p_text);

/**
 * \brief               Función para leer los datos guardados en un archivo.
 * \param p_path        Ruta del archivo que se quiere leer.
 * \param p_lines       Buffer en donde se quieren guardar los datos.
 * \param p_buffer      Tamaño del buffer.
 * \param p_terminator  Delimitador para separar los datos guardados.
 * \returns             -1: No se pudo abrir el archivo.
 *                     >-1: Número de datos guardados.
 */
int read_file(const char *p_path, char p_lines[][128], size_t p_buffer_size, char p_terminator = '\n');

/**
 * \brief           Función para obtener el número de líneas totales de un archivo.
 * \param p_path    Ruta del archivo del que se quiere obtener el número de líneas.
 * \returns         -1: No se pudo leer el archivo.
 *                 >-1: Número de líneas.
 */
int get_number_of_lines(const char *p_path);

/**
 * \brief           Cuenta los renglones de un archivo de texto, incluido un último renglón
 *                  sin salto de línea (get_number_of_lines() solo cuenta los saltos).
 * \param p_path    Ruta del archivo.
 * \returns         -1: No se pudo leer el archivo.
 *                 >-1: Número de renglones.
 */
int count_lines(const char *p_path);

/**
 * \brief           Reescribe un archivo con los renglones dados, cada uno con su salto de línea.
 * \param p_path    Ruta del archivo.
 * \param p_lines   Renglones a escribir.
 * \param p_count   Número de renglones.
 * \returns         true: Se escribió el archivo.
 *                  false: No se pudo abrir el archivo.
 */
bool write_lines(const char *p_path, char p_lines[][128], size_t p_count);

/**
 * \brief   Crea el candado de /Eventos.txt. Se llama una vez, antes de crear las tareas.
 *
 *          General_Task guarda los eventos y HTTP_Task los lee y los borra. Sin candado, una
 *          tarea podía leer o recortar el archivo a la mitad de una escritura de la otra.
 */
void init_events_file();

/**
 * \brief               Toma el candado de /Eventos.txt.
 * \param p_timeout_ms  Espera máxima en ms, o EVENTS_LOCK_FOREVER.
 * \returns             true si se tomó el candado.
 */
bool lock_events_file(uint32_t p_timeout_ms = EVENTS_LOCK_FOREVER);

/** \brief Suelta el candado de /Eventos.txt. */
void unlock_events_file();

/**
 * \brief           Guarda al final de /Eventos.txt un evento que no se pudo enviar al servidor.
 * \param p_event   Evento que se quiere guardar: [{...}].
 * \returns         true: El evento se pudo guardar de manera exitosa.
 *                  false: El evento no se pudo guardar.
 */
bool save_event(const char *p_event);

/**
 * \brief               Lee los eventos más viejos de /Eventos.txt, desde el inicio del archivo.
 *
 *                      Toma cada evento completo aunque venga pegado a otro en el mismo
 *                      renglón, y descarta los pedazos de eventos cortados.
 *
 * \param p_events      Buffer de salida: cada evento como objeto {...}, sin corchetes.
 * \param p_max_events  Eventos que caben en p_events.
 * \param p_read_bytes  Bytes del inicio del archivo que abarcan los eventos leídos y los
 *                      pedazos descartados: lo que se le pasa a erase_events() al enviarlos.
 * \param p_discarded   Pedazos descartados dentro de p_read_bytes.
 * \returns             -1: No se pudo leer el archivo.
 *                     >-1: Número de eventos en p_events.
 */
int get_events(char p_events[][EVENT_TEXT_SIZE], size_t p_max_events, size_t *p_read_bytes, size_t *p_discarded);

/**
 * \brief               Borra del inicio de /Eventos.txt los eventos ya enviados al servidor.
 *
 *                      Los eventos guardados mientras se enviaba el lote quedan después de
 *                      p_read_bytes y se conservan.
 *
 * \param p_read_bytes  Bytes que regresó get_events().
 * \returns             true: Los eventos pudieron ser eliminados.
 *                      false: No se pudieron eliminar los eventos.
 */
bool erase_events(size_t p_read_bytes);

/**
 * \brief               Función para guardar parámetros.
 * \param p_params      Buffer que guarda la información de los parámetros.
 * \param p_params_pos  Buffer que guarda la posición de los parámetros en el archivo.
 * \param p_params_num  Número de parámetros a guardar.
 * \returns             true: El parámetro se guardo de manera exitosa.
 *                      false: No se pudo guardar el parámetro.
 */
bool save_parameter(const char *p_path, const char **p_params, uint8_t *p_param_pos, size_t p_params_num);

/**
 * \brief               Función para guardar la información de un despacho, que se utilizará para la impresión de los tickets.
 * \param p_dispatch    Información del despacho.
 * \param p_delete      Variable utilizada para saber si se quiere eliminar el resto del contenido del archivo.
 * \returns             true: El despacho fue guardado correctamente.
 *                      false: No se pudo guardar el despacho.
 */
bool save_dispatch(const char *p_dispatch, bool p_delete = false);

/**
 * \brief                   Función para obtener el último despacho guardado.
 * \param p_last_dispatch   Buffer en donde se guardara el despacho.
 * \returns                 -1: No se pudo leer el último despacho.
 *                         >-1: Tamaño del buffer.
 */
int get_last_dispatch(char p_last_dispatch[128]);

/**
 * \brief                           Función para obtener una cantidad de determinada de despachos guardados.
 * \param p_dispatches              Buffer en donde se guaradarán los despachos.
 * \param p_number_of_dispatches    Cantidad de despachos que se quieren leer.
 * \returns                         true: Los despachos fueron guardados en el buffer con éxito.
 *                                  false: No se pudieron guardar los despachos.
 */
bool get_dispatches(char p_dispatches[][128], uint8_t p_number_of_dispatches);

#endif