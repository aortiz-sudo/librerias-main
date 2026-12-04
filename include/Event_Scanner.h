/**
 * \file    Event_Scanner.h
 *
 * \brief   Separa los eventos guardados en /Eventos.txt y arma con ellos el lote para la
 *          plataforma.
 *
 *          Cada evento se guarda como [{...}] seguido de \r\n, pero el archivo puede traer
 *          eventos pegados en un mismo renglón o cortados por un reinicio a media escritura.
 *          Event_Scanner no depende de los renglones: toma cada {...} completo, descarta los
 *          pedazos y dice cuántos bytes del inicio del archivo ya procesó, que son los que se
 *          borran al enviar el lote.
 *
 *          No usa Arduino ni la SD, para poder probarlo en la PC.
 */
#ifndef _EVENT_SCANNER_H
#define _EVENT_SCANNER_H

#include <stddef.h>
#include <string.h>

#define EVENT_TEXT_SIZE 256   ///< Buffer de un evento: el objeto {...} sin corchetes, con su terminador.

/**
 * \class   Event_Scanner
 * \brief   Lee el archivo de eventos por pedazos, desde el inicio, hasta juntar un lote.
 */
class Event_Scanner
{
    public:
        /**
         * \param p_events      Buffer de salida: un objeto {...} terminado en nulo por evento.
         * \param p_max_events  Eventos que caben en p_events.
         * \param p_scan_limit  Bytes del archivo que se revisan como máximo en una lectura. Así
         *                      un archivo con mucha basura no detiene la tarea; lo revisado se
         *                      borra y la siguiente lectura sigue adelante.
         */
        Event_Scanner(char (*p_events)[EVENT_TEXT_SIZE], size_t p_max_events, size_t p_scan_limit)
            : m_events(p_events), m_max_events(p_max_events), m_scan_limit(p_scan_limit) {}

        /**
         * \brief           Procesa el siguiente pedazo del archivo.
         * \param p_data    Bytes leídos.
         * \param p_length  Número de bytes.
         * \returns         true: necesita más datos.
         *                  false: ya juntó el lote o llegó al límite de lectura.
         */
        bool feed(const char *p_data, size_t p_length)
        {
            for(size_t i = 0; i < p_length && m_state != SCAN_DONE; i++)
                step(p_data[i]);

            return m_state != SCAN_DONE;
        }

        /**
         * \brief   Fin del archivo. El último evento puede venir sin "]" o cortado: se toma
         *          si está completo y si no se descarta.
         */
        void finish()
        {
            if(m_state == SCAN_DONE)
                return;

            if(m_state == SCAN_EVENT)
                end_event();

            m_safe = m_pos;
            m_state = SCAN_DONE;
        }

        /** \returns Eventos completos que se juntaron. */
        size_t events() const { return m_count; }

        /** \returns Bytes del inicio del archivo que ya se procesaron y se pueden borrar. */
        size_t read_bytes() const { return m_safe; }

        /** \returns Pedazos de eventos (o basura) que se descartaron dentro de read_bytes(). */
        size_t discarded() const { return m_discarded; }

        /**
         * \brief           Revisa que un texto sea un evento completo: un objeto plano {"...}.
         * \param p_text    Objeto sin corchetes.
         * \param p_length  Longitud del texto.
         * \returns         true si se puede mandar a la plataforma.
         */
        static bool is_valid_event(const char *p_text, size_t p_length)
        {
            if(p_length < 3 || p_text[0] != '{' || p_text[1] != '"' || p_text[p_length - 1] != '}')
                return false;

            size_t quotes = 0;

            for(size_t i = 1; i < p_length - 1; i++)
            {
                unsigned char c = (unsigned char)p_text[i];

                // Sin caracteres de control ni llaves internas: un pedazo de otro evento o
                // bytes dañados harían que el servidor rechazara el lote completo.
                if(c < 0x20 || c > 0x7E || c == '{' || c == '}')
                    return false;

                if(c == '"')
                    quotes++;
            }

            return quotes % 2 == 0;
        }

    private:
        enum scan_state_t
        {
            SCAN_OUTSIDE,   ///< Entre eventos: solo deberían venir saltos de línea.
            SCAN_EVENT,     ///< Dentro de un evento, después de su "[".
            SCAN_SKIP,      ///< Dentro de un pedazo más largo que cualquier evento: se ignora.
            SCAN_DONE,      ///< Lote completo, límite de lectura o fin del archivo.
        };

        char (*m_events)[EVENT_TEXT_SIZE];
        size_t m_max_events;
        size_t m_scan_limit;

        scan_state_t m_state = SCAN_OUTSIDE;
        size_t m_count = 0;         ///< Eventos completos en m_events.
        size_t m_length = 0;        ///< Longitud del evento que se está leyendo.
        size_t m_pos = 0;           ///< Bytes del archivo ya revisados.
        size_t m_safe = 0;          ///< Bytes que se pueden borrar: nunca a la mitad de un evento.
        size_t m_discarded = 0;
        bool m_junk = false;        ///< Dentro de una racha de basura fuera de los eventos.

        void begin_event()
        {
            m_state = SCAN_EVENT;
            m_length = 0;
            m_junk = false;
        }

        void end_event()
        {
            m_events[m_count][m_length] = '\0';

            if(is_valid_event(m_events[m_count], m_length))
                m_count++;
            else
                m_discarded++;
        }

        void step(char p_c)
        {
            // Un evento a la mitad sí se termina de leer: mide menos de EVENT_TEXT_SIZE.
            if(m_state != SCAN_EVENT && m_pos >= m_scan_limit)
            {
                m_state = SCAN_DONE;
                return;
            }

            bool line_end = p_c == '\r' || p_c == '\n';

            switch(m_state)
            {
                case SCAN_OUTSIDE:
                    if(m_count >= m_max_events)
                    {
                        // Lote completo: solo se toma el salto de línea del último evento.
                        if(!line_end)
                        {
                            m_state = SCAN_DONE;
                            return;
                        }
                    }
                    else if(p_c == '[')
                    {
                        // m_safe se queda antes del "[" hasta que el evento termine.
                        begin_event();
                        m_pos++;
                        return;
                    }
                    else if(line_end || p_c == ' ' || p_c == '\t')
                        m_junk = false;
                    else if(!m_junk)
                    {
                        m_junk = true;
                        m_discarded++;
                    }

                    m_pos++;
                    m_safe = m_pos;
                    return;

                case SCAN_EVENT:
                    if(p_c == '[')
                    {
                        // Empezó otro evento sin que este cerrara: se guardó sin "]" o se cortó.
                        end_event();
                        m_safe = m_pos;

                        if(m_count >= m_max_events)
                        {
                            m_state = SCAN_DONE;
                            return;
                        }

                        begin_event();
                        m_pos++;
                        return;
                    }

                    if(p_c == ']' || line_end)
                    {
                        end_event();
                        m_state = SCAN_OUTSIDE;
                        m_pos++;
                        m_safe = m_pos;
                        return;
                    }

                    if(m_length >= EVENT_TEXT_SIZE - 1)
                    {
                        // Más largo que cualquier evento: se descarta hasta donde termine.
                        m_discarded++;
                        m_state = SCAN_SKIP;
                        m_pos++;
                        m_safe = m_pos;
                        return;
                    }

                    m_events[m_count][m_length++] = p_c;
                    m_pos++;
                    return;

                case SCAN_SKIP:
                    if(p_c == '[')
                    {
                        m_safe = m_pos;
                        begin_event();
                        m_pos++;
                        return;
                    }

                    if(p_c == ']' || line_end)
                        m_state = SCAN_OUTSIDE;

                    m_pos++;
                    m_safe = m_pos;
                    return;

                case SCAN_DONE:
                    return;
            }
        }
};

/**
 * \brief           Arma el lote que se manda a la plataforma: [evento,evento,...].
 * \param p_batch   Buffer de salida.
 * \param p_size    Tamaño de p_batch. Con p_count * (EVENT_TEXT_SIZE + 1) + 2 siempre cabe.
 * \param p_events  Eventos sin corchetes, cada uno terminado en nulo.
 * \param p_count   Número de eventos.
 * \returns         Longitud del lote, o 0 si no cabe en p_batch.
 */
inline size_t build_event_batch(char *p_batch, size_t p_size, const char (*p_events)[EVENT_TEXT_SIZE], size_t p_count)
{
    size_t used = 0;

    if(p_size < 3)
        return 0;

    p_batch[used++] = '[';

    for(size_t i = 0; i < p_count; i++)
    {
        size_t length = strlen(p_events[i]);

        // Coma, evento, "]" y el nulo.
        if(used + 1 + length + 2 > p_size)
        {
            p_batch[0] = '\0';
            return 0;
        }

        if(i > 0)
            p_batch[used++] = ',';

        memcpy(p_batch + used, p_events[i], length);
        used += length;
    }

    p_batch[used++] = ']';
    p_batch[used] = '\0';

    return used;
}

#endif
