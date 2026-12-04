#include "SD_Card.h"

bool write_to_file(const char *p_path, const char *p_text)
{
  File file = SD.open(p_path, FILE_WRITE);

  if(!file)
  {
    logger.logln("No se pudo abrir el archivo");
    return false;
  }

  file.print(p_text);
  file.close();

  return true;
}

bool append_to_file(const char *p_path, const char *p_text)
{
  File file = SD.open(p_path, FILE_APPEND);

  if(!file)
  {
    logger.logln("No se pudo abrir el archivo");
    return false;
  }

  file.print(p_text);
  file.close();

  return true;
}

int read_file(const char *p_path, char p_lines[][128], size_t p_buffer_size, char p_terminator)
{
  File file = SD.open(p_path, FILE_READ);

  if(!file)
  {
    logger.logln("No se pudo abrir el archivo");
    return -1;
  }

  size_t index = 0;
  size_t count = 0;
  
  while(file.available())
  {
    char c = file.read();

    if(c != '\r' && c != '\n')
    {
      p_lines[count][index] = c;
      index++;
    }

    if(c == p_terminator || index >= 126)
    {
      p_lines[count][index] = '\0';
      count++;
      index = 0;
    }

    if(count >= p_buffer_size)
      break;
  }

  // Último renglón sin salto de línea al final del archivo: antes se perdía.
  if(index > 0 && count < p_buffer_size)
  {
    p_lines[count][index] = '\0';
    count++;
  }

  file.close();

  return count;
}

int count_lines(const char *p_path)
{
  File file = SD.open(p_path, FILE_READ);

  if(!file)
    return -1;

  int count = 0;
  bool pending = false;

  while(file.available())
  {
    char c = file.read();

    if(c == '\n')
    {
      count++;
      pending = false;
      vTaskDelay(1 / portTICK_PERIOD_MS);
    }
    else if(c != '\r')
      pending = true;
  }

  file.close();

  return pending ? count + 1 : count;
}

bool write_lines(const char *p_path, char p_lines[][128], size_t p_count)
{
  File file = SD.open(p_path, FILE_WRITE);

  if(!file)
  {
    logger.logln("No se pudo abrir el archivo");
    return false;
  }

  for(size_t i = 0; i < p_count; i++)
  {
    file.print(p_lines[i]);
    file.print("\r\n");
  }

  file.close();

  return true;
}

int get_number_of_lines(const char *p_path)
{
  int count = 0;

  File file = SD.open(p_path, FILE_READ);

  if(!file)
  {
    logger.logln("No se pudo abrir el archivo");
    return -1;
  }

  while(file.available())
  {
    if(file.read() == '\n')
    {
      count++;
      vTaskDelay(1 / portTICK_PERIOD_MS);
    }
  }
  
  file.close();
    
  return count;
}

/// Candado de /Eventos.txt y /Eventos_tmp.txt (ver init_events_file()).
static SemaphoreHandle_t events_mutex = nullptr;

void init_events_file()
{
  if(events_mutex == nullptr)
    events_mutex = xSemaphoreCreateMutex();
}

bool lock_events_file(uint32_t p_timeout_ms)
{
  if(events_mutex == nullptr)
    return true;

  TickType_t ticks = p_timeout_ms == EVENTS_LOCK_FOREVER ? portMAX_DELAY : pdMS_TO_TICKS(p_timeout_ms);

  return xSemaphoreTake(events_mutex, ticks) == pdTRUE;
}

void unlock_events_file()
{
  if(events_mutex != nullptr)
    xSemaphoreGive(events_mutex);
}

/**
 * @brief   Con el candado tomado: indica si existe /Eventos.txt. Si un recorte se cortó
 *          entre borrar /Eventos.txt y renombrar el temporal, primero lo recupera.
 */
static bool events_file_exists()
{
  if(SD.exists(EVENTS_PATH))
    return true;

  if(!SD.exists(EVENTS_TMP_PATH))
    return false;

  bool renamed = SD.rename(EVENTS_TMP_PATH, EVENTS_PATH);
  logger.logln(renamed ? "Se recupero /Eventos.txt de un recorte que no termino." : "No se pudo recuperar /Eventos.txt del archivo temporal.");

  return renamed;
}

/**
 * @brief   Copia p_length bytes de la posición actual de p_from al final de p_to.
 * @return  true si se copiaron todos.
 */
static bool copy_bytes(File &p_from, File &p_to, size_t p_length)
{
  uint8_t chunk[EVENTS_CHUNK_SIZE];

  while(p_length > 0)
  {
    size_t length = p_from.read(chunk, p_length < sizeof(chunk) ? p_length : sizeof(chunk));

    if(length == 0 || p_to.write(chunk, length) != length)
      return false;

    p_length -= length;

    // Con un archivo grande la copia tarda: se cede el núcleo a las otras tareas.
    vTaskDelay(1);
  }

  return true;
}

bool save_event(const char *p_event)
{
  // El evento y su salto de línea en una sola escritura. Eran dos: si el equipo se
  // reiniciaba entre ellas, el siguiente evento quedaba pegado en el mismo renglón.
  char line[EVENT_TEXT_SIZE + 4];
  int length = snprintf(line, sizeof(line), "%s\r\n", p_event);

  if(length < 0 || length >= (int)sizeof(line))
  {
    logger.logln("No se pudo guardar el evento: no cabe en el renglon.");
    return false;
  }

  lock_events_file();
  events_file_exists();

  File file = SD.open(EVENTS_PATH, FILE_APPEND, true);
  bool save = file && file.write((const uint8_t *)line, length) == (size_t)length;

  if(file)
    file.close();

  unlock_events_file();

  if(save)
    logger.debugln("Evento guardado con exito.");
  else
    logger.logln("No se pudo guardar el evento.");

  return save;
}

int get_events(char p_events[][EVENT_TEXT_SIZE], size_t p_max_events, size_t *p_read_bytes, size_t *p_discarded)
{
  *p_read_bytes = 0;
  *p_discarded = 0;

  lock_events_file();

  // El archivo solo existe desde que un evento no se pudo enviar. Sin esto, cada minuto
  // send_last_events() registraba "No se pudo abrir el archivo".
  if(!events_file_exists())
  {
    unlock_events_file();
    return 0;
  }

  File file = SD.open(EVENTS_PATH, FILE_READ);

  if(!file)
  {
    unlock_events_file();
    logger.logln("No se pudo abrir el archivo de eventos.");
    return -1;
  }

  Event_Scanner scanner(p_events, p_max_events, EVENTS_SCAN_LIMIT);
  char chunk[EVENTS_CHUNK_SIZE];
  size_t size = file.size();
  size_t offset = 0;
  bool more = true;

  while(more && offset < size)
  {
    size_t remaining = size - offset;
    size_t length = file.read((uint8_t *)chunk, remaining < sizeof(chunk) ? remaining : sizeof(chunk));

    if(length == 0)
      break;

    offset += length;
    more = scanner.feed(chunk, length);
  }

  // Solo al llegar de verdad al final: si la lectura falló a la mitad, lo que falta no
  // se da por leído.
  if(more && offset >= size)
    scanner.finish();

  file.close();
  unlock_events_file();

  if(more && offset < size)
  {
    logger.logln("No se pudo leer completo el archivo de eventos.");

    if(scanner.events() == 0)
      return -1;
  }

  *p_read_bytes = scanner.read_bytes();
  *p_discarded = scanner.discarded();

  return (int)scanner.events();
}

bool erase_events(size_t p_read_bytes)
{
  if(p_read_bytes == 0)
    return true;

  // 1) Sin el candado, para no detener a General_Task mientras se copia un archivo grande:
  //    lo que sigue a los eventos enviados pasa al temporal. Mientras tanto solo se pueden
  //    agregar eventos al final, después de los "copied" bytes que se ven al abrirlo.
  File file = SD.open(EVENTS_PATH, FILE_READ);
  File tmp = SD.open(EVENTS_TMP_PATH, FILE_WRITE, true);

  if(!file || !tmp)
  {
    if(file)
      file.close();

    if(tmp)
      tmp.close();

    logger.logln("No se pudo abrir el archivo de eventos para borrar los enviados.");
    return false;
  }

  size_t copied = file.size();
  bool ok = p_read_bytes <= copied && file.seek(p_read_bytes) && copy_bytes(file, tmp, copied - p_read_bytes);

  file.close();

  // 2) Con el candado: los eventos guardados durante el envío y la copia, y el cambio
  //    de archivo.
  lock_events_file();

  if(ok)
  {
    file = SD.open(EVENTS_PATH, FILE_READ);
    size_t size = file ? file.size() : 0;

    ok = file && size >= copied && file.seek(copied) && copy_bytes(file, tmp, size - copied);

    if(file)
      file.close();
  }

  tmp.close();

  // Si el equipo se apaga entre remove() y rename(), events_file_exists() recupera el
  // temporal en el siguiente acceso.
  if(ok)
    ok = SD.remove(EVENTS_PATH) && SD.rename(EVENTS_TMP_PATH, EVENTS_PATH);
  else
    SD.remove(EVENTS_TMP_PATH);

  unlock_events_file();

  if(!ok)
    logger.logln("No se pudieron borrar los eventos enviados de /Eventos.txt.");

  return ok;
}

bool save_parameter(const char *p_path, const char **p_params, uint8_t *p_param_pos, size_t p_param_num)
{ 
  // count_lines() cuenta también un último renglón sin salto de línea. Con
  // get_number_of_lines() ese renglón no se contaba y se borraba al reescribir.
  int lines = count_lines(p_path);

  if(lines < 1)
    return false;

  char sd_parameters[lines][128];
  int read = read_file(p_path, sd_parameters, lines, '\n');

  // read_file() regresa -1 si no abre el archivo; antes eso pasaba como éxito y se
  // escribía el buffer sin inicializar.
  if(read <= 0)
  {
    logger.logln("Error al guardar los parametros.");
    return false;
  }

  size_t counter = 0;

  logger.logln("Guardando parametros...");

  for(int i = 0; i < read; i++)
  {
    if(counter < p_param_num && i == p_param_pos[counter])
    {
      strncpy(sd_parameters[i], p_params[counter], 127);
      sd_parameters[i][127] = '\0';
      counter++;
    }
  }

  // Se reescribe de una sola vez (antes eran un vaciado y dos escrituras por renglón):
  // el archivo queda a medias durante mucho menos tiempo si se va la luz.
  bool save = write_lines(p_path, sd_parameters, read);

  logger.logln(save ? "Parametros guardados exitosamente." : "Error al guardar los parametros.");

  return save;
}

bool save_dispatch(const char *p_dispatch, bool p_delete)
{
  bool file_exists = SD.exists(DISPATCHES_PATH);

  File file;

  bool save;

  if(!file_exists || p_delete)
  {
    file = SD.open(DISPATCHES_PATH, FILE_WRITE, true);

    if(!file)
    {
      logger.logln("No se pudo abrir el archivo");
      return false;
    }

    file.close();

    save = write_to_file(DISPATCHES_PATH, p_dispatch);
  }
  else if(file_exists && !p_delete)
    save = append_to_file(DISPATCHES_PATH, p_dispatch);

  if(save)
    append_to_file(DISPATCHES_PATH, "\r\n");

  return save;
}

int get_last_dispatch(char p_last_dispatch[128])
{
  size_t lines = get_number_of_lines(DISPATCHES_PATH);

  if(lines < 1)
    return 0;

  File file = SD.open(DISPATCHES_PATH, FILE_READ);

  if(!file)
  {
    logger.logln("No se pudo abrir el archivo");
    return -1;
  }

  size_t char_counter = 0;
  size_t line_counter = 0;

  while(file.available())
  {
    char c = file.read();

    if(line_counter == lines - 1)
    {
      file.seek(char_counter);
      size_t length = file.readBytesUntil('!', p_last_dispatch, 128);
      p_last_dispatch[length] = '!';
      p_last_dispatch[length + 1] = '\0';
      
      return 1;
    }

    if(c)
      char_counter++;

    if(c == '\n')
      line_counter++;
  }

  return -2;
}

bool get_dispatches(char p_dispatches[][128], uint8_t p_number_of_dispatches)
{
  File file = SD.open(DISPATCHES_PATH, FILE_READ);

  if(!file)
  {
    logger.logln("No se pudo abrir el archivo");
    return false;
  }

  uint8_t dispatch_counter = 0;
  uint8_t buffer = 0;

  while(file.available())
  {
    char data = file.read();
    
    if(data == '.' || isDigit(data) || data == ';')
      p_dispatches[dispatch_counter][buffer++] = data;
    
    if(data == '!')
    {
      p_dispatches[dispatch_counter][buffer++] = '!';
      p_dispatches[dispatch_counter][buffer++] = '\0';
      dispatch_counter++;
      buffer = 0;
    }

    if(dispatch_counter >= p_number_of_dispatches)
      break;
  }

  return true;
}