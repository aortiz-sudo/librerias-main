#include "State.h"
#include "Screen.h"

float State::m_volume = 0.0f;
float State::m_price = 0.0f;
float State::m_dispatched_volume = 0.0f;
float State::m_dispatched_cost = 0.0f;
bool State::m_quantity_dispatch = false;

//template <typename T>
//State::state_callback<T> State::callback_holder<T>::m_fn = nullptr;

uint8_t State::increment_counter(uint8_t p_current_counter, uint8_t p_max_counter)
{
    screen_state current_state = this->m_device->get_screen_state();
    uint8_t reset_val = (current_state != DATE_AND_HOUR_SCREEN_STATE) ? 1 : 0;
    reset_val = (current_state == BRIGHTNESS_SCREEN_STATE) ? p_max_counter : reset_val;

    uint8_t counter = (p_current_counter >= p_max_counter) ? reset_val : (p_current_counter + 1);

    return counter;
}

uint8_t State::decrement_counter(uint8_t p_current_counter, uint8_t p_max_counter)
{
    screen_state current_state = this->m_device->get_screen_state();
    uint8_t compare_val = (current_state != DATE_AND_HOUR_SCREEN_STATE) ? 1  : 0;
    uint8_t reset_val = (current_state == BRIGHTNESS_SCREEN_STATE) ? 1 : p_max_counter;

    uint8_t counter = (p_current_counter > compare_val) ? (p_current_counter - 1) : reset_val;

    return counter;
}

void State::handle_special_key(char p_key, uint8_t p_counter)
{
    switch(p_key)
    {
        case ENTER:
            if(this->m_counter > 0 && this->m_menu && p_counter > 0)
                this->m_device->set_transition(true, this->m_next_states[p_counter - 1]);
            return;

        case UP:
            if(this->m_menu)
            {
                this->m_counter = decrement_counter(this->m_counter, this->m_max_counter);
                this->m_device->request_pic_update();
                logger.debugln(this->m_counter);
            }
            return;

        case DOWN:
            if(this->m_menu)
            {
                this->m_counter = increment_counter(this->m_counter, this->m_max_counter);
                this->m_device->request_pic_update();
                logger.debugln(this->m_counter);
            }
            return;

        case LOCK:
            this->m_device->set_transition(true, INITIAL_SCREEN_STATE);
            return;

        case BACK:
            this->m_device->set_transition(true, this->m_last_state);
        return;

        case CLEAR:
            if(p_counter > 0)
            {
                this->m_counter = 0;
                this->m_device->request_pic_update();
            }
        return;
    }
}

void initial_state::draw()
{
    logger.debugln("PANTALLA INICIAL\r\nPresione cualquier tecla para iniciar");
    this->m_device->change_pic();

    this->m_state_callback_function(nullptr, 0);
}

void initial_state::screen(char p_key)
{
    if(p_key)
        this->m_device->set_transition(true, LOG_IN_SCREEN_STATE);
}

void initial_state::reset()
{
    this->m_counter = 0;
}

void login_state::draw()
{
    logger.debugln("PANTALLA LOGIN\r\nIntroduzca la contraseña");
    this->m_device->change_pic();
    this->m_device->write_to_address(DISPLAY_PASSWORD_ADDRESS, (uint8_t *)this->m_password_text, sizeof(this->m_password_text) - 1);
    // En la primera pasada screen() escribe en el renglón de avisos la versión del ESP32 o,
    // con el gabinete abierto, el aviso del gabinete.
    this->m_cabinet_notice = false;
    this->m_notice_pending = true;
}

void login_state::write_notice(const char *p_message)
{
    char field[DISPLAY_WRONG_PASS_TEXT_LENGTH];
    size_t length = p_message ? strnlen(p_message, sizeof(field)) : 0;

    if(length > 0)
        memcpy(field, p_message, length);

    memset(field + length, ' ', sizeof(field) - length);
    this->m_device->write_to_address(DISPLAY_WRONG_PASS_ADDRESS, (uint8_t *)field, sizeof(field));
}

void login_state::screen(char p_key)
{
    this->m_next_state = this->m_device->get_calibration_pin_state() ? MENU_CAL_SCREEN_STATE : MENU_SCREEN_STATE;

    // Con el gabinete abierto (sin el puente de calibración) no se puede iniciar sesión:
    // se avisa en el renglón de "Clave invalida" y se descarta lo tecleado hasta que se
    // cierre. Solo se puede regresar a la pantalla inicial. Sin aviso, el renglón muestra
    // la versión del ESP32.
    bool cabinet_locked = this->m_device->cabinet_locked();

    if(this->m_notice_pending || cabinet_locked != this->m_cabinet_notice)
    {
        this->m_notice_pending = false;
        this->m_cabinet_notice = cabinet_locked;
        write_notice(cabinet_locked ? this->m_cabinet_message : this->m_device->get_version_text());

        if(cabinet_locked)
            reset();
    }

    if(cabinet_locked)
    {
        if(p_key == BACK || p_key == LOCK)
            handle_special_key(p_key);
        return;
    }

    // Cualquier tecla quita "Clave invalida" y regresa la versión.
    if(p_key)
        write_notice(this->m_device->get_version_text());

    if(isDigit(p_key) && m_digit_counter < m_max_counter)
    {
        this->m_keypad_buffer[this->m_digit_counter] = p_key;
        m_password_text[this->m_digit_counter] = '*';
        logger.debugln(this->m_password_text);
        m_digit_counter++;
        this->m_device->write_to_address(DISPLAY_PASSWORD_ADDRESS, (uint8_t *)this->m_password_text, sizeof(this->m_password_text) - 1); 
        return;
    }
    
    handle_special_key(p_key);

    if(p_key == CLEAR)
    {
        this->m_password_text[this->m_digit_counter - 1] = ' ';
        this->m_digit_counter = (this->m_digit_counter != 0) ? (this->m_digit_counter - 1) : 0;
        logger.debugln(this->m_password_text);
        this->m_device->write_to_address(DISPLAY_PASSWORD_ADDRESS, (uint8_t *)this->m_password_text, sizeof(this->m_password_text) - 1);

        return;
    }
    
    if(p_key == ENTER)
    {
        this->m_state_callback_function((uint8_t *)this->m_keypad_buffer, sizeof(m_keypad_buffer));
        reset();
    }
        
}

void login_state::reset()
{
    memset(this->m_keypad_buffer, '\0', sizeof(this->m_keypad_buffer));
    memset(this->m_password_text, ' ', 4);
    this->m_password_text[4] = '\0';

    this->m_digit_counter = 0;
    this->m_counter = 0;

    this->m_device->write_to_address(DISPLAY_PASSWORD_ADDRESS, (uint8_t *)this->m_password_text, sizeof(this->m_password_text) - 1);
}

void menu_state::draw()
{
    logger.debugln("PANTALLA MENU\r\nBienvenido\r\n1. Despacho\r\n2. Re-impresion\r\n3. Configuracion");
    this->m_device->change_pic();
}

void menu_state::screen(char p_key)
{
    calibration = this->m_device->get_calibration_pin_state();

    if(calibration)
    {
        this->m_device->set_transition(true, MENU_CAL_SCREEN_STATE);
        return;
    }

    if(!p_key)
        return;

    if(!isDigit(p_key))
    {
        handle_special_key(p_key, this->m_counter);
        return;
    }

    if(p_key >= '1' && p_key <= this->m_max_counter + (uint8_t)('0'))
    {
        this->m_counter = (uint8_t)(p_key - '0');
        this->m_device->request_pic_update();
        logger.debugln(this->m_counter);
        return;
    }
}

void menu_state::reset()
{
    this->m_counter = 0;
}

void menu_cal_state::draw()
{
    logger.debugln("PANTALLA MENU\r\nBienvenido\r\n1. Despacho\r\n2. Re-impresion\r\n3. Configuracion\r\n4. Calibracion");

    this->m_device->change_pic();
}

void menu_cal_state::screen(char p_key)
{
    calibration =this->m_device->get_calibration_pin_state();

    if(!calibration)
    {
        this->m_device->set_transition(true, MENU_SCREEN_STATE);
        return;
    }

    if(!isDigit(p_key))
    {
        handle_special_key(p_key, this->m_counter);
        return;
    }

    if(p_key >= '1' && p_key <= this->m_max_counter + (uint8_t)('0'))
    {
        this->m_counter = (uint8_t)(p_key - '0');
        this->m_device->request_pic_update();
        logger.debugln(this->m_counter);
        return;
    }
}

void menu_cal_state::reset()
{
    this->m_counter = 0;
}

void dispatch_menu_state::draw()
{
    logger.debugln("PANTALLA ELECCION DE DESPACHO\r\n1. Despacho por cantidad\r\n2. Despacho libre\r\n");
    this->m_device->change_pic();
}

void dispatch_menu_state::screen(char p_key)
{
    this->m_last_state = this->m_device->get_calibration_pin_state() ? MENU_CAL_SCREEN_STATE : MENU_SCREEN_STATE;

    if(!isDigit(p_key))
    {
        handle_special_key(p_key, this->m_counter);
        return;
    }

    if(p_key == '1' || p_key =='2')
    {
        this->m_counter = (uint8_t)(p_key - '0');
        this->m_device->request_pic_update();
        logger.debugln(this->m_counter);
        return;
    }
}

void dispatch_menu_state::reset()
{
    this->m_counter = 0;
}

void reprint_menu_state::draw()
{
    logger.debugln("PANTALLA RE-IMPRESION\r\n1. Reimprimir ultimo ticket\r\n2. Reimprimir ticket de todo el dia");
    this->m_device->change_pic();
}

void reprint_menu_state::screen(char p_key)
{
    this->m_last_state = this->m_device->get_calibration_pin_state() ? MENU_CAL_SCREEN_STATE : MENU_SCREEN_STATE;

    if(!isDigit(p_key))
    {
        handle_special_key(p_key, this->m_counter);

        if(p_key == ENTER && this->m_counter > 0)
        {
            this->m_state_callback_function(nullptr, (int)this->m_counter);
            this->m_device->set_transition(false);
            return;
        }

        return;
    }

    if(p_key == '1' || p_key == '2')
    {
        this->m_counter = (uint8_t)(p_key - '0');
        this->m_device->request_pic_update();
        logger.debugln(this->m_counter);
        return;
    }
}

void reprint_menu_state::reset()
{
    this->m_counter = 0;
}

void config_menu_state::draw()
{
    logger.debugln("PANTALLA CONFIGURACION\r\n1. Fecha y hora\r\n2. Precio\r\n3. Datos del ticket\r\n4. Brillo de la pantalla");
    this->m_device->change_pic();
}

void config_menu_state::screen(char p_key)
{
    this->m_last_state = this->m_device->get_calibration_pin_state() ? MENU_CAL_SCREEN_STATE : MENU_SCREEN_STATE;

    if(!isDigit(p_key))
    {
        handle_special_key(p_key, this->m_counter);

        return;
    }

    if(p_key >= '1' && p_key <= '4')
    {
        this->m_counter = (uint8_t)(p_key - '0');
        this->m_device->request_pic_update();
        logger.debugln(this->m_counter);
        return;
    }
}

void config_menu_state::reset()
{
    this->m_counter = 0;
}

void calibration_state::draw()
{
    logger.debugln("PANTALLA CALIBRACION\r\n1. Flujo medido: \r\n2. Fujo patron:");
    this->m_device->change_pic();
}

void calibration_state::screen(char p_key)
{
    this->m_last_state = this->m_device->get_calibration_pin_state() ? MENU_CAL_SCREEN_STATE : MENU_SCREEN_STATE;

    if((isDigit(p_key) && this->m_digit_counter < this->m_max_digit_counter & this->m_counter > 1) || p_key == CLEAR)
    {
        this->m_int_standard_liters = this->m_device->write_int_value<uint32_t>(DISPLAY_STANDARD_FLOW_ADDRESS, m_int_standard_liters, p_key); 
        logger.debugln(this->m_int_standard_liters);
        return;
    }
    else
    if(!isDigit(p_key))
    {
        //handle_special_key(p_key, this->m_counter);
        
        if(p_key == ENTER)
        {
            this->m_counter = 1;
            this->m_state_callback_function((uint8_t *)&this->m_float_measured_liters, 0);
            this->m_device->set_calibrating(true);
        }
        else if(p_key == BACK)
        {
            if(this->m_counter < this->m_max_counter)
            {
                this->m_state_callback_function((uint8_t *)&this->m_float_measured_liters, 3);
                this->m_counter++;
            }
            
            if(this->m_counter == 3)
            {
                this->m_float_standard_liters = (float)(this->m_int_standard_liters) / 100.0f;
                this->m_state_callback_function((uint8_t *)&this->m_float_standard_liters, 2);
                this->m_device->set_transition(true, this->m_last_state);
            }

           this->m_device->set_calibrating(false);
        }
    }

    if(this->m_device->get_calibrating())
    {
        this->m_state_callback_function((uint8_t *)&this->m_float_measured_liters, 1);
        this->m_int_measured_liters = (uint32_t)(this->m_float_measured_liters * 100.0f);
        this->m_device->write_to_address(DISPLAY_MEASURED_FLOW_ADDRESS, (uint8_t *)&this->m_int_measured_liters, sizeof(this->m_int_measured_liters), true);
    }
}

void calibration_state::reset()
{
    this->m_counter = 0;
    this->m_int_measured_liters = 0;
    this->m_int_standard_liters = 0;
    this->m_float_measured_liters = 0.0f;
    this->m_float_standard_liters = 0.0f;

    this->m_device->write_to_address(DISPLAY_STANDARD_FLOW_ADDRESS, (uint8_t *)&this->m_int_standard_liters, sizeof(this->m_int_standard_liters), true);
    this->m_device->write_to_address(DISPLAY_MEASURED_FLOW_ADDRESS, (uint8_t *)&this->m_int_measured_liters, sizeof(this->m_int_measured_liters), true);
}

void quantity_dispatch_state::draw()
{
    logger.debugln("PANTALLA DESPACHO POR CANTIDAD\r\n1. Cantidad en litros:\r\n2. Cantidad en precio:");
    this->m_device->write_int_value<uint32_t>(DISPLAY_VOLUME_DISPATCH_ADDRESS, this->m_int_volume);
    this->m_device->write_int_value<uint32_t>(DISPLAY_PRICE_DISPATCH_ADDRESS, this->m_int_cost);
    this->m_device->change_pic();
    this->m_price = this->m_device->get_price();
}

void quantity_dispatch_state::screen(char p_key)
{
    if(this->m_counter > 0)
    {
        this->m_current_index = this->m_counter - 1;
        this->m_other_index = (this->m_current_index == 0) ? 1 : 0; 
    }

    if(p_key)
    {
        // Primera pulsación de UP/DOWN: UP selecciona opción de arriba (litros),
        // DOWN selecciona opción de abajo (precio). Después alternan normalmente.
        if((p_key == UP || p_key == DOWN) && this->m_counter == 0)
        {
            this->m_counter = (p_key == UP) ? 1 : 2;
            this->m_device->request_pic_update();
            this->m_digit_counter[0] = 0;
            this->m_digit_counter[1] = 0;
            this->m_dispatch_values[0] = 0;
            this->m_dispatch_values[1] = 0;
            return;
        }

        handle_special_key(p_key, 0);

        if(p_key == UP || p_key == DOWN)
        {
            this->m_digit_counter[0] = 0;
            this->m_digit_counter[1] = 0;
            this->m_dispatch_values[0] = 0;
            this->m_dispatch_values[1] = 0;

            return;
        }

        if(p_key == ENTER && this->m_int_volume > 0 && this->m_int_cost > 0)
        {
            m_quantity_dispatch = true;
            m_volume = m_int_volume / 100.00;
            this->m_device->set_transition(true, this->m_next_states[0]);
            return;
        }
        
        if(isDigit(p_key) && this->m_digit_counter[this->m_current_index] < this->m_max_digit_counter && this->m_counter > 0 || p_key == CLEAR)
        {
            this->m_dispatch_values[this->m_current_index] = this->m_device->write_int_value<uint32_t>(this->m_addresses[this->m_current_index], this->m_dispatch_values[this->m_current_index], p_key);
            this->m_dispatch_values[this->m_other_index] = (this->m_current_index == 1) ? (uint32_t)(round(this->m_dispatch_values[this->m_current_index] / this->m_price)) : (uint32_t)(round(this->m_price * this->m_dispatch_values[this->m_current_index]));
            this->m_device->write_to_address(this->m_addresses[this->m_other_index], (uint8_t *)&this->m_dispatch_values[this->m_other_index], sizeof(uint32_t), true);
            this->m_int_volume = this->m_dispatch_values[0];
            this->m_int_cost = this->m_dispatch_values[1];
            logger.debug("INT VOLUME: ");
            logger.debugln(this->m_int_volume);
            logger.debug("FLOAT VOLUME: ");
            logger.debugln(this->m_int_volume / 100.0);
            logger.debug("INT COST: ");
            logger.debugln(this->m_int_cost);
            logger.debug("FLOAT COST: ");
            logger.debugln(this->m_int_cost / 100.0);

            if(!(p_key == '0' && this->m_dispatch_values[this->m_current_index] == 0))
                this->m_digit_counter[this->m_current_index] = (p_key == CLEAR && this->m_digit_counter[this->m_current_index] > 0) ? this->m_digit_counter[this->m_current_index]  - 1 : this->m_digit_counter[this->m_current_index]  + 1;
        }
    }
}

void quantity_dispatch_state::reset()
{
    this->m_counter = 0;
    this->m_digit_counter[0] = 0;
    this->m_digit_counter[1] = 0;
    this->m_dispatch_values[0] = 0;
    this->m_dispatch_values[1] = 0;
    this->m_int_volume = 0;
    this->m_int_cost = 0;
    this->m_device->write_int_value<uint32_t>(DISPLAY_VOLUME_DISPATCH_ADDRESS, this->m_int_volume);
    this->m_device->write_int_value<uint32_t>(DISPLAY_PRICE_DISPATCH_ADDRESS, this->m_int_cost);
}

void dispatch_state::draw()
{
    logger.debugln("PANTALLA DESPACHO");
    this->m_device->change_pic();
    m_price = this->m_device->get_price();
    uint32_t zero = 0;
    this->m_device->write_to_address(DISPLAY_DISPATCHED_VOLUME_ADDRESS, (uint8_t *)&zero, sizeof(zero));
    this->m_device->write_to_address(DISPLAY_DISPATCHED_COST_ADDRESS, (uint8_t *)&zero, sizeof(zero));

    // El tag se empieza a leer hasta que se presiona "iniciar". Mientras, el cuadro de
    // texto muestra el producto.
    this->m_device->set_dispatching(false);
    this->m_counter = 0;
    this->m_cabinet_open = false;
    this->m_cabinet_stop = false;
    write_message(nullptr);
}

void dispatch_state::lock_session()
{
    logger.logln("Sesion bloqueada por el gabinete.");
    this->m_device->set_transition(true, INITIAL_SCREEN_STATE);
}

void dispatch_state::write_message(const char *p_message)
{
    const char *text = p_message ? p_message : this->m_device->get_product();
    char field[DISPLAY_PRODUCT_TEXT_LENGTH];
    size_t length = strnlen(text, DISPLAY_MESSAGE_LENGTH);

    memcpy(field, text, length);
    memset(field + length, ' ', sizeof(field) - length);
    this->m_device->write_to_address(DISPLAY_PRODUCT_ADDRESS, (uint8_t *)field, sizeof(field));
}

void dispatch_state::set_balance_message(float p_liters)
{
    int length = snprintf(this->m_balance_message, sizeof(this->m_balance_message), "Saldo %.2f L", p_liters);

    // Desde 10,000 L ya no caben los decimales en el renglón.
    if(length < 0 || length > DISPLAY_MESSAGE_LENGTH)
        snprintf(this->m_balance_message, sizeof(this->m_balance_message), "Saldo %.0f L", p_liters);
}

void dispatch_state::begin_dispatch()
{
    // Un tag con límite trae su saldo (allowance >= 0). Por cantidad, lo escrito ya se
    // recortó al saldo; en despacho libre, el saldo es hasta donde se despacha.
    float allowance = this->m_device->get_tag_allowance();
    bool limited = allowance >= 0.0f;

    this->m_has_target = m_quantity_dispatch || limited;
    this->m_target = m_quantity_dispatch ? m_volume : allowance;
    this->m_show_balance = !m_quantity_dispatch && limited;
    this->m_confirm_pending = false;

    if(this->m_show_balance)
        set_balance_message(allowance);

    dispatch_initialized = true;
    run_dispatch();
}

void dispatch_state::run_dispatch()
{
    this->m_counter = 1;
    this->m_device->set_dispatching(true);
    this->m_state_callback_function((uint8_t *)&m_dispatched_volume, 0);
    write_message(this->m_show_balance ? this->m_balance_message : nullptr);
}

void dispatch_state::pause_dispatch()
{
    this->m_counter = 2;
    this->m_device->set_dispatching(false);
    this->m_state_callback_function((uint8_t *)&m_dispatched_volume, 2);
}

void dispatch_state::finish_dispatch()
{
    this->m_counter = 3;
    this->m_state_callback_function((uint8_t *)&m_dispatched_volume, 3);
    this->m_device->stop_tag_reading();
    write_message(nullptr);
}

void dispatch_state::screen(char p_key)
{
    // El tag lo lee General_Task (get_rfid_data en main.cpp) solo para iniciar y para
    // reanudar: "iniciar" lo pide y el despacho arranca con el primer tag registrado; en
    // una pausa, "iniciar" lo vuelve a pedir y se reanuda con el tag que lo inició.
    // Mientras se despacha no se lee. Si la plataforma apagó la validación (validarTag) no se
    // pide el tag: "iniciar" arranca y reanuda directo. La regla se fija al presionar
    // "iniciar" y no cambia hasta terminar el despacho.
    bool tag_changed = this->m_device->tag_message_changed();
    bool tag_detected = this->m_device->get_tag_detected();

    // Gabinete abierto (sin el puente de calibración). Antes de despachar se bloquea la
    // sesión, como en los menús. Despachando o en pausa, el despacho se detiene y ya solo
    // se puede terminar: ticket, evento y se bloquea la sesión. Se revisa antes de atender
    // la tecla, para que no se arranque ni se reanude en la misma pasada.
    bool cabinet_open = this->m_device->cabinet_locked();
    bool cabinet_changed = cabinet_open != this->m_cabinet_open;
    this->m_cabinet_open = cabinet_open;

    if(cabinet_open && !this->m_cabinet_stop && (this->m_counter == 1 || this->m_counter == 2))
    {
        if(this->m_counter == 1)
            pause_dispatch();

        // Si en la pausa ya se pedía el tag para reanudar, se deja de leer.
        this->m_device->suspend_tag_reading();
        this->m_cabinet_stop = true;
        cabinet_changed = false;
        write_message(this->m_cabinet_message);
        logger.logln("Gabinete abierto: despacho detenido, solo se puede terminar.");
    }

    switch(this->m_counter)
    {
        case 0: // 0x12 - PRESS_TO_START: iniciar o salir
        {
            if(cabinet_open)
            {
                lock_session();
            }
            else if(p_key == BACK)
            {
                this->m_device->set_transition(true, DISPATCH_MENU_SCREEN_STATE);
            }
            else if(this->m_confirm_pending)
            {
                // La cantidad escrita pasaba del saldo del tag y se recortó: no arranca hasta
                // que el despachador ve el saldo y vuelve a presionar "iniciar". El tag ya se
                // leyó, así que no tiene que seguir frente al lector.
                if(p_key == ENTER)
                    begin_dispatch();
            }
            else if(!this->m_device->get_tag_reading())
            {
                // "Iniciar" solo pide el tag; el despacho arranca en cuanto se lee. Sin
                // validación arranca directo, sin saldo ni asignación.
                if(p_key == ENTER)
                {
                    // La regla vale para todo este despacho: pausas y evento final.
                    this->m_device->latch_tag_validation();

                    if(this->m_device->dispatch_requires_tag())
                    {
                        this->m_device->start_tag_reading();
                        write_message(this->m_reading_tag_message);
                    }
                    else
                    {
                        begin_dispatch();
                    }
                }
            }
            else if(tag_detected)
            {
                // Ya se leyó el tag: no se vuelve a leer hasta una pausa. Se conservan su
                // saldo y su asignación.
                this->m_device->suspend_tag_reading();
                float allowance = this->m_device->get_tag_allowance();

                if(m_quantity_dispatch && allowance >= 0.0f && m_volume > allowance)
                {
                    m_volume = allowance;
                    this->m_confirm_pending = true;
                    set_balance_message(allowance);
                    write_message(this->m_balance_message);
                }
                else
                {
                    begin_dispatch();
                }
            }
            else if(tag_changed)
            {
                // Se leyó un tag que no está registrado: se muestra el motivo y se
                // sigue leyendo hasta que se presente uno válido o se salga.
                const char *message = this->m_device->get_tag_message();
                write_message(message ? message : this->m_reading_tag_message);
            }
            break;
        }

        case 1: // 0x13 - DISPATCHING_STARTED: detener
        {
            // Despachando no se lee el tag: solo se pausa con "detener" (o el gabinete).
            if(p_key == BACK)
                pause_dispatch();
            break;
        }

        case 2: // 0x14 - DISPATCHING_IDLE (pausado): reanudar o terminar
        {
            if(this->m_cabinet_stop)
            {
                // Se abrió el gabinete: ya no se reanuda, aunque se cierre. Al terminar se
                // imprime el ticket con lo despachado y se bloquea la sesión.
                if(p_key == BACK)
                {
                    finish_dispatch();
                    lock_session();
                }
                else if(p_key == ENTER)
                {
                    write_message(this->m_finish_only_message);
                }
                else if(cabinet_changed)
                {
                    write_message(cabinet_open ? this->m_cabinet_message : this->m_finish_only_message);
                }
                break;
            }

            if(p_key == BACK)
            {
                finish_dispatch();
            }
            else if(this->m_device->get_tag_reading())
            {
                // Se pidió reanudar: se reanuda en cuanto se lee el tag que inició el
                // despacho. Con otro tag se muestra el motivo y se sigue leyendo.
                if(tag_detected)
                {
                    this->m_device->suspend_tag_reading();
                    run_dispatch();
                }
                else if(tag_changed)
                {
                    const char *message = this->m_device->get_tag_message();
                    write_message(message ? message : this->m_reading_tag_message);
                }
            }
            else if(p_key == ENTER)
            {
                // Como al iniciar, "iniciar" solo pide el tag. Sin validación se reanuda directo.
                // Se usa la regla con la que arrancó el despacho, no la vigente.
                if(this->m_device->dispatch_requires_tag())
                {
                    this->m_device->resume_tag_reading();
                    write_message(this->m_reading_tag_message);
                }
                else
                {
                    run_dispatch();
                }
            }
            break;
        }

        case 3: // 0x15 - DISPATCHING_FINISH: salir
        {
            if(cabinet_open)
                lock_session();
            else if(p_key == BACK)
                this->m_device->set_transition(true, DISPATCH_MENU_SCREEN_STATE);
            break;
        }
    }

    // Actualización continua de volumen/costo despachado
    if(this->m_device->get_dispatching())
    {
        this->m_state_callback_function((uint8_t *)&m_dispatched_volume, 1);
        m_dispatched_cost = m_price * m_dispatched_volume;
        uint32_t int_dispatched_liters = (uint32_t)(m_dispatched_volume * 100);
        uint32_t int_dispatched_cost = (uint32_t)(m_dispatched_cost * 100);
        this->m_device->write_to_address(DISPLAY_DISPATCHED_VOLUME_ADDRESS, (uint8_t *)&int_dispatched_liters, sizeof(uint32_t), true);
        this->m_device->write_to_address(DISPLAY_DISPATCHED_COST_ADDRESS, (uint8_t *)&int_dispatched_cost, sizeof(uint32_t), true);
    }

    // Finalizar automáticamente al llegar a la cantidad escrita o al saldo del tag
    if(this->m_has_target && m_dispatched_volume >= this->m_target && this->m_counter == 1)
    {
        this->m_device->set_dispatching(false);
        this->m_state_callback_function((uint8_t *)&m_dispatched_volume, 1);
        m_dispatched_cost = m_price * m_dispatched_volume;
        uint32_t int_dispatched_liters = (uint32_t)(m_dispatched_volume * 100);
        uint32_t int_dispatched_cost = (uint32_t)(m_dispatched_cost * 100);
        this->m_device->write_to_address(DISPLAY_DISPATCHED_VOLUME_ADDRESS, (uint8_t *)&int_dispatched_liters, sizeof(uint32_t), true);
        this->m_device->write_to_address(DISPLAY_DISPATCHED_COST_ADDRESS, (uint8_t *)&int_dispatched_cost, sizeof(uint32_t), true);
        finish_dispatch();
    }
}

void dispatch_state::reset()
{
    dispatch_initialized = false;
    this->m_has_target = false;
    this->m_target = 0.0f;
    this->m_confirm_pending = false;
    this->m_show_balance = false;
    this->m_cabinet_open = false;
    this->m_cabinet_stop = false;
    this->m_counter = 0;
    m_dispatched_volume = 0.0;
    m_dispatched_cost = 0.0;
    this->m_device->set_dispatching(false);
    this->m_device->stop_tag_reading();
    this->m_device->tag_message_changed();
    m_volume = 0;
    m_quantity_dispatch = false;

    uint32_t zero = 0;

    this->m_device->write_to_address(DISPLAY_DISPATCHED_VOLUME_ADDRESS, (uint8_t *)&zero, sizeof(uint32_t), true);
    this->m_device->write_to_address(DISPLAY_DISPATCHED_COST_ADDRESS, (uint8_t *)&zero, sizeof(uint32_t), true);
}

void date_and_hour_state::draw()
{
    logger.debugln("PANTALLA FECHA Y HORA");
    this->m_device->change_pic();

    for(int i = 0; i < 5; i++)
        this->m_rtc_info[i] = this->m_device->write_int_value<uint16_t>(this->m_rtc_info_addresses[i],  this->m_rtc_info[this->m_counter]);
}

void date_and_hour_state::screen(char p_key)
{
    if(this->m_last_counter != this->m_counter)
    {
        this->m_digit_counter = 0;
        this->m_last_counter = this->m_counter;
    }

    if(!isDigit(p_key) && p_key != CLEAR)
    {
        handle_special_key(p_key, 0);

        if(p_key == ENTER)
            this->m_state_callback_function(this->m_rtc_info, sizeof(this->m_rtc_info));

        return;
    }
    
    if((isDigit(p_key) && this->m_digit_counter < this->m_max_digit_counter) || p_key == CLEAR)
    {
        this->m_rtc_info[this->m_counter] = this->m_device->write_int_value<uint16_t>(this->m_rtc_info_addresses[this->m_counter],  (uint16_t)this->m_rtc_info[this->m_counter], p_key);
        logger.debugln(this->m_rtc_info[this->m_counter]);

        if(!(p_key == '0' && this->m_rtc_info[this->m_counter] == 0))
        {
            this->m_digit_counter = (p_key == CLEAR && this->m_digit_counter > 0) ? this->m_digit_counter - 1 : this->m_digit_counter + 1;
            this->m_digit_counter = (this->m_digit_counter > this->m_max_counter) ? this->m_max_digit_counter : this->m_digit_counter; 
        }
    }
}

void date_and_hour_state::reset()
{
    this->m_counter = 0;
    this->m_digit_counter = 0;

    for(int i = 0; i < 5; i++)
        this->m_rtc_info[i] = this->m_device->write_int_value<uint16_t>(this->m_rtc_info_addresses[i],  this->m_rtc_info[this->m_counter]);
}

void price_state::draw()
{
    logger.debugln("PANTALLA PRECIO");
    m_price = this->m_device->get_price();
    this->m_device->change_pic();
    this->m_int_price = (uint16_t)(this->m_price * 100);
    this->m_int_new_price = 0;
    this->m_device->write_to_address(DISPLAY_CURRENT_PRICE_ADDRESS, (uint8_t *)&this->m_int_price, sizeof(uint16_t), true);
    this->m_device->write_to_address(DISPLAY_NEW_PRICE_ADDRESS, (uint8_t *)&this->m_int_new_price, sizeof(uint16_t), true);
    logger.debugln(this->m_price);
}

void price_state::screen(char p_key)
{
    if(!isDigit(p_key) && p_key != CLEAR)
    {
        handle_special_key(p_key);

        if(p_key == ENTER && this->m_int_new_price > 0)
        {
            m_price = this->m_int_new_price / 100.0;
            this->m_device->write_to_address(DISPLAY_CURRENT_PRICE_ADDRESS, (uint8_t *)&this->m_int_new_price, sizeof(uint16_t), true);
            this->m_int_new_price = 0;
            this->m_device->write_to_address(DISPLAY_NEW_PRICE_ADDRESS, (uint8_t *)&this->m_int_new_price, sizeof(uint16_t), true);
            this->m_device->set_price(m_price);
            this->m_state_callback_function((uint8_t *)&m_price, 1);
            this->m_digit_counter = 0;
        }
        else if(p_key == BACK)
            this->m_int_new_price = 0;

        return;
    }
    
    if(((isDigit(p_key)) && this->m_digit_counter < this->m_max_digit_counter) || p_key == CLEAR)
    {
        this->m_int_new_price = this->m_device->write_int_value<uint16_t>(DISPLAY_NEW_PRICE_ADDRESS, this->m_int_new_price, p_key);
        
        if(!(p_key == 0 && this->m_int_new_price == 0))
        {
            this->m_digit_counter = (p_key == CLEAR && this->m_digit_counter > 0) ? this->m_digit_counter - 1 : this->m_digit_counter + 1;
            this->m_digit_counter = (this->m_digit_counter > this->m_max_digit_counter) ? this->m_max_digit_counter : this->m_digit_counter;
        }

        logger.debugln(this->m_int_new_price);
    }
}

void price_state::reset()
{
    this->m_counter = 0;
    this->m_int_new_price = 0;
    this->m_int_price = 0;
    this->m_digit_counter = 0;
}

void ticket_info_state::draw()
{
    logger.debugln("PANTALLA DATOS DEL TICKET");
    this->m_device->change_pic();
    this->m_state_callback_function(nullptr, 1);
}

void ticket_info_state::screen(char p_key)
{  
    if(!isDigit(p_key))
    {
        handle_special_key(p_key);

        if(p_key == CLEAR && this->m_show)
            this->m_show = false;

        return;
    }
}

void ticket_info_state::reset()
{
    this->m_counter = 0;
    this->m_show = false;

    this->m_state_callback_function(nullptr, 2);
}

void brightness_state::draw()
{
    logger.debugln("PANTALLA BRILLO");
    this->m_device->change_pic();
    this->m_brightness = this->m_device->get_brightness();
    this->m_bar_value = this->m_brightness;
    logger.debugln(this->m_bar_value);
    logger.debugln(this->m_brightness);
    this->m_device->write_to_address(DISPLAY_BRIGHTNESS_BAR_ADDRESS, (uint8_t *)&this->m_bar_value, sizeof(uint16_t), true);
}

void brightness_state::screen(char p_key)
{
    if(!isDigit(p_key))
    {
        handle_special_key(p_key);

        if(p_key == ENTER)
        {
            this->m_state_callback_function((uint8_t *)&this->m_bar_value, 1);
            this->m_brightness = this->m_bar_value;
            this->m_save = true;
            this->m_device->set_transition(true, this->m_last_state);

            return;
        }
        
        if(p_key == UP || p_key == DOWN)
        {
            this->m_bar_value = (p_key == DOWN ) ? this->m_bar_value - 10 : this->m_bar_value + 10;
            this->m_bar_value = (this->m_bar_value <= 10) ? 10 : this->m_bar_value;
            this->m_bar_value = (this->m_bar_value >= 100) ? 100 : this->m_bar_value;
            this->m_device->write_to_address(DISPLAY_BRIGHTNESS_BAR_ADDRESS, (uint8_t *)&this->m_bar_value, sizeof(uint16_t), true);
            this->m_device->set_brightness(this->m_bar_value);
            logger.debugln(this->m_bar_value);

            return;
        }

        if(p_key == BACK && !this->m_save)
        {
            this->m_device->set_brightness(this->m_brightness);
            return;
        }
    }
}

void brightness_state::reset()
{
    this->m_counter = 0;
    this->m_bar_value = 0;
    this->m_save = false;
    this->m_brightness = 0;
}