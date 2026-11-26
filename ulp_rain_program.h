// The ULP program counting rain tips (GPIO 34, falling edge) and wind pulses (GPIO 35, rising edge):
// the body of an ulp_insn_t array, included between its braces (no include guard on purpose).
// v7.02: moved here from AIO9_5.0.ino ULP_COUNTING() so the bench test (bench/tests/test_ulp_rain.c)
// runs the very same instructions in a ULP interpreter.
// Needs: ulp.h, I_GPIO_READ (HULP), WIND_SAMPLING_US, WIND_DEBOUNCE_CYCLES and the U_* word numbers.


      // rf_count, cur_state, prev_state, debounced_state,  debounce_cnt;
      // read the rf pin into cur_state;
      // check if this cur_state is different from the previous state
      // (prev_state)
      // if different, store this cur_state as the prev_state for next time
      // processing
      // and also start a debouncing algo. init decbounce_cnt
      // --- RAINFALL SECTION (Falling Edge 1 -> 0) ---
      // v7.02: rain hold-off after a counted tip (bucket rebound), counted down 1 per run (1 ms)
      I_MOVI(R3, 0), I_LD(R0, R3, U_RF_HOLDOFF), M_BL(20, 1),
      I_SUBI(R0, R0, 1), I_ST(R0, R3, U_RF_HOLDOFF),
      M_LABEL(20),

      I_GPIO_READ(GPIO_NUM_34), // R0 = current state of GPIO 34 (RTC_IO 4)

      I_MOVI(R3, 0), I_LD(R1, R3, U_PREV_STATE), // R1 = prev_state

      I_MOVR(R2, R0),     // R2 = current state
      I_ADDR(R0, R1, R2), // R0 = R1 + R2
      M_BGE(1, 2),        // If both are 1 (2), states haven't changed -> Jump 1
      M_BL(1, 1),         // If both are 0 (0), states haven't changed -> Jump 1

      // States are different, start debouncing
      I_MOVI(R3, 0), I_ST(R2, R3, U_PREV_STATE), // prev_state = current
      I_MOVI(R0, (10000 / WIND_SAMPLING_US)),     // Scaled to maintain 10ms total rain debounce
      I_ST(R0, R3, U_DEBOUNCE_CNT),
      M_BX(4), // Skip to next sensor while debouncing

      M_LABEL(1), I_MOVI(R3, 0), I_LD(R0, R3, U_DEBOUNCE_CNT),
      M_BGE(2, 1), // If count > 0, go to decrement
      M_BX(4),     // If 0, no change, skip to next sensor

      M_LABEL(2), I_SUBI(R0, R0, 1), I_MOVI(R3, 0),
      I_ST(R0, R3, U_DEBOUNCE_CNT), M_BGE(4, 1), // If still > 0, exit

      // Debounce finished! Validate state change
      I_MOVI(R3, 0), I_LD(R1, R3, U_PREV_STATE), // R1 = new stable state
      I_LD(R2, R3, U_DEBOUNCED_STATE),           // R2 = old stable state
      I_ADDR(R0, R1, R2), M_BGE(4, 2),           // Steady High (1+1=2) -> Skip
      M_BL(4, 1),                                // Steady Low (0+0=0) -> Skip

      I_ST(R1, R3, U_DEBOUNCED_STATE), // Update stable state

      // Transition detected! Is it Falling Edge (1 -> 0)?
      I_ADDI(R0, R1, 0),
      M_BGE(4,
            1), // If new state is High (1), it's a 0->1 transition, skip count

      // If we are here, it's a 1 -> 0 transition (TIP)
      // v7.02: within RF_HOLDOFF_MS of the last counted tip it is that tip's bucket rebounding
      // (counted twice before): not a new tip. Else start the hold-off and count it.
      I_LD(R0, R3, U_RF_HOLDOFF), M_BGE(4, 1),
      I_MOVI(R0, RF_HOLDOFF_TICKS), I_ST(R0, R3, U_RF_HOLDOFF),
      // Check Calibration Mode
      I_LD(R0, R3, U_CALIB_MODE), M_BGE(10, 1),

      // Normal Count
      I_LD(R0, R3, U_RF_COUNT), I_ADDI(R0, R0, 1), I_ST(R0, R3, U_RF_COUNT),
      M_BX(4),

      M_LABEL(10), // Calibration Count
      I_LD(R0, R3, U_CALIB_COUNT), I_ADDI(R0, R0, 1),
      I_ST(R0, R3, U_CALIB_COUNT),

      // --- WIND SECTION (Rising Edge 0 -> 1) ---
      M_LABEL(4),
      I_GPIO_READ(GPIO_NUM_35), // R0 = current state of GPIO 35 (RTC_IO 5)
      I_MOVI(R3, 0), I_LD(R1, R3, U_WIND_PREV_STATE), // R1 = prev_state

      I_MOVR(R2, R0),     // R2 = current state
      I_ADDR(R0, R1, R2), // R0 = R1 + R2
      M_BGE(11, 2),        // If both are 1 (2), states haven't changed -> Jump 11
      M_BL(11, 1),         // If both are 0 (0), states haven't changed -> Jump 11

      // States are different, start debouncing
      I_MOVI(R3, 0), I_ST(R2, R3, U_WIND_PREV_STATE), // prev_state = current
      I_MOVI(R0, WIND_DEBOUNCE_CYCLES),               // Parameterized wind debounce loop count
      I_ST(R0, R3, U_WIND_DEBOUNCE_CNT),
      M_BX(5), // Skip to exit while debouncing

      M_LABEL(11), I_MOVI(R3, 0), I_LD(R0, R3, U_WIND_DEBOUNCE_CNT),
      M_BGE(12, 1), // If count > 0, go to decrement
      M_BX(5),      // If 0, no change, skip to exit

      M_LABEL(12), I_SUBI(R0, R0, 1), I_MOVI(R3, 0),
      I_ST(R0, R3, U_WIND_DEBOUNCE_CNT), M_BGE(5, 1), // If still > 0, exit

      // Debounce finished! Validate state change
      I_MOVI(R3, 0), I_LD(R1, R3, U_WIND_PREV_STATE), // R1 = new stable state
      I_LD(R2, R3, U_WIND_DEBOUNCED_STATE),           // R2 = old stable state
      I_ADDR(R0, R1, R2), M_BGE(5, 2),           // Steady High (1+1=2) -> Skip
      M_BL(5, 1),                                // Steady Low (0+0=0) -> Skip

      I_ST(R1, R3, U_WIND_DEBOUNCED_STATE), // Update stable state

      // Transition detected! Is it Rising Edge (0 -> 1)?
      I_ADDI(R0, R1, 0),
      M_BL(5, 1), // If new state is Low (0), it's a 1->0 transition, skip (Wind is Rising Edge only)

      // Rising Edge!
      // v5.68 FIX: ULP Anemometer Debounce added successfully
      I_LD(R0, R3, U_WIND_COUNT), I_ADDI(R0, R0, 1), I_ST(R0, R3, U_WIND_COUNT),

      M_LABEL(5), I_HALT()
