/* USER CODE BEGIN Header */
/**
 ******************************************************************************
 * @file           : main.c
 * @brief          : Main program body
 ******************************************************************************
 * @attention
 *
 * Copyright (c) 2026 STMicroelectronics.
 * All rights reserved.
 *
 * This software is licensed under terms that can be found in the LICENSE file
 * in the root directory of this software component.
 * If no LICENSE file comes with this software, it is provided AS-IS.
 *
 ******************************************************************************
 */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "GlobalVar.h"
#include "audio.h"
#include "SM16208.h"
#include "GPIO.h"
#include "key_detect.h"
#include "boot_anim.h"
#include "rotate_anim.h"
#include "timer.h"
#include <string.h>

void SystemClock_Config(void);
static void Power_WaitForOn(u8 wait_for_release);

/* Game transitions run in the main loop; TIM16 only scans the board. */
typedef enum
{
    GAME_SHOW_NUMBER,
    GAME_NUMBER_GAP,
    GAME_PLAY,
    GAME_TIMED_INTRO,
    GAME_TIMED_PLAY,
    GAME_TIMED_EXPIRED,
    GAME_RESULT,
    GAME_CELEBRATE,
    GAME_WAIT_CLEAR,
    GAME_COMPLETE
} GameState;

#define NUMBER_MS         1800u
#define NUMBER_GAP_MS      250u
#define REVEAL_COLUMN_MS   100u
#define PASS_MS           2600u
#define PASS_BLINK_MS     1200u
#define BOARD_BLINK_MS     180u
#define COLOR_STEP_MS      150u

/* Grade thresholds are elapsed milliseconds. Timeout takes priority. */
#define TIMED_LIMIT_MS     70000u
#define COUNTDOWN_SECONDS     10u
#define SECOND_MS           1000u
#define GRADE_S_MS         12000u
#define GRADE_A_MS         24000u
#define GRADE_B_MS         36000u
#define GRADE_C_MS         48000u
#define RESULT_MS           2500u
#define INTRO_BAR_BLINK_MS   400u

static u8 timed_result;
static u8 last_countdown_second;
static u8 result_image;

static u8 Game_IsTimedLevel(void)
{
    return curr_level + 1u < level_count &&
           level_arr[curr_level].color != level_arr[curr_level + 1u].color;
}

static u8 Game_Grade(u32 elapsed)
{
    if (elapsed >= TIMED_LIMIT_MS) return IMAG_INDEX_E;
    if (elapsed <= GRADE_S_MS) return IMAG_INDEX_S;
    if (elapsed <= GRADE_A_MS) return IMAG_INDEX_A;
    if (elapsed <= GRADE_B_MS) return IMAG_INDEX_B;
    if (elapsed <= GRADE_C_MS) return IMAG_INDEX_C;
    return IMAG_INDEX_D;
}

static GameState game_state;
static u32 state_started;
static u16 digit_divisor;

/* Debug-only overlay: preserve both game state and its elapsed time. */
static u8 rotate_active;
static u32 rotate_started;
static const u8 *rotate_saved_frame;
static u8 rotate_saved_color;
static u8 rotate_saved_progress;

static void Rotate_Start(u32 now)
{
    if (!rotate_active)
    {
        rotate_saved_frame = disp_ptr;
        rotate_saved_color = ledColor;
        rotate_saved_progress = progress_val;
        rotate_started = now;
        rotate_active = 1u;
    }
}

static void Rotate_Update(u32 now)
{
    static u8 frames[2][8];
    static u8 next_frame;
    u32 elapsed = now - rotate_started;

    if (Rotate_Render(elapsed, frames[next_frame]))
    {
        disp_ptr = rotate_saved_frame;
        ledColor = rotate_saved_color;
        progress_val = rotate_saved_progress;
        state_started += elapsed;
        rotate_active = 0u;
    }
    else
    {
        /* Publish all eight rows atomically; never edit the displayed buffer. */
        disp_ptr = frames[next_frame];
        next_frame ^= 1u;
    }
}

#define BLOCK_STABLE_MS  150u
#define ERROR_BLINK_MS   200u

/* Each byte is one row, bit 0 on the left. Unique rotations, no reflection. */
static const u32 block_shapes[16][4] = {
    { 0x00000F01u, 0x01010103u, 0x0000080Fu, 0x03020202u }, /* Red L */
    { 0x00010307u, 0x00040607u, 0x00070604u, 0x00070301u }, /* Kite */
    { 0x00020703u, 0x00020706u, 0x00060702u, 0x00030702u }, /* Fish */
    { 0x00000705u, 0x00030103u, 0x00000507u, 0x00030203u }, /* Small U */
    { 0x00020207u, 0x00040704u, 0x00070202u, 0x00010701u }, /* Green T */
    { 0x00010303u, 0x00000607u, 0x00030302u, 0x00000703u }, /* P */
    { 0x00030604u, 0x00060301u, 0x00010306u, 0x00040603u }, /* W */
    { 0x00000F09u, 0x03010103u, 0x0000090Fu, 0x03020203u }, /* Large U */
    { 0x00000F06u, 0x01030301u, 0x0000060Fu, 0x02030302u }, /* Blue steps */
    { 0x00010107u, 0x00040407u, 0x00070404u, 0x00070101u }, /* Triangle */
    { 0x02020702u, 0x00040F04u, 0x02070202u, 0x00020F02u }, /* Large cross */
    { 0x00000306u, 0x00020301u },                           /* Small Z */
    { 0x0000000Fu, 0x01010101u },                           /* Yellow bar */
    { 0x00050702u, 0x00030603u, 0x00020705u, 0x00060306u }, /* Rocket */
    { 0x00020702u },                                        /* Small cross */
    { 0x00000E07u, 0x01030302u }                            /* Large Z */
};

static struct {
    uint64_t sample;
    uint64_t errors;
    uint64_t placed[16];
    u32 changed;
    u32 blink_started;
    u8 count;
    u8 pending;
    u8 phase;
} blocks;

static u8 Block_Color(uint64_t cells)
{
    u8 i, angle;

    if (!cells)
        return NONE;
    while (!(cells & 0xFFu))
        cells >>= 8;
    while (!(cells & 0x0101010101010101ULL))
        cells >>= 1;

    for (i = 0; i < 16; ++i)
        for (angle = 0; angle < 4; ++angle)
            if (cells == block_shapes[i][angle])
                return (u8)(1u << (i / 4u));
    return NONE;
}

/* Split simultaneous, separated additions without connecting across row edges. */
static uint64_t Block_Component(uint64_t cells)
{
    uint64_t part = cells & (0ULL - cells);
    uint64_t previous;
    do
    {
        previous = part;
        part |= cells & ((previous << 8) | (previous >> 8) |
                         ((previous & 0x7F7F7F7F7F7F7F7FULL) << 1) |
                         ((previous & 0xFEFEFEFEFEFEFEFEULL) >> 1));
    } while (part != previous);
    return part;
}

static void Block_Check(uint64_t target)
{
    uint64_t added = blocks.sample;
    u8 i = 0;

    /* Keep intact pieces separate even when the next piece touches them. */
    blocks.errors = 0;
    while (i < blocks.count)
    {
        uint64_t part = blocks.placed[i];
        if ((added & part) != part)
        {
            blocks.placed[i] = blocks.placed[--blocks.count];
            continue;
        }
        added &= ~part;
        ++i;
    }

    while (added)
    {
        uint64_t part = Block_Component(added);
        added &= ~part;
        if (Block_Color(part))
            blocks.placed[blocks.count++] = part;
        else
        {
            /* A partially seated piece can first look like a smaller shape. */
            for (i = 0; i < blocks.count; ++i)
            {
                if (Block_Color(blocks.placed[i] | part))
                {
                    blocks.placed[i] |= part;
                    part = 0;
                    break;
                }
            }
            /* A single stuck sense line looks like eight keys in one column.
             * Suppress only this warning, never change the board used to pass. */
            u8 column = (u8)part;
            if (column && !(column & (column - 1u)) &&
                part == 0x0101010101010101ULL * column)
                continue;

            /* Unknown groups have no reliable boundary. Only flag excess cells. */
            blocks.errors |= part & ~target;
        }
    }

    for (i = 0; i < blocks.count; ++i)
    {
        uint64_t part = blocks.placed[i];
        if ((part & ~target) || !(Block_Color(part) & level_arr[curr_level].color))
            blocks.errors |= part;
    }
}

/* Reveal whole columns from left to right, keeping earlier columns lit. */
static void Game_ShowPuzzle(u32 elapsed)
{
    static u8 frames[2][8];
    static u8 next_frame;
    static u8 last_mask;
    const u8 *target = level_arr[curr_level].data;
    u8 mask = 1u;
    u8 columns = 0u;
    u8 row;

    if (elapsed >= 7u * REVEAL_COLUMN_MS)
    {
        disp_ptr = target;
        return;
    }

    for (row = 0; row < 8u; ++row)
        columns |= target[row];
    while (mask && !(columns & mask))
        mask <<= 1;
    mask = (u8)((mask << (elapsed / REVEAL_COLUMN_MS + 1u)) - 1u);
    if ((columns & mask) == columns)
    {
        disp_ptr = target;
        return;
    }
    if (mask == last_mask && disp_ptr == frames[next_frame ^ 1u])
        return;

    for (row = 0; row < 8u; ++row)
        frames[next_frame][row] = target[row] & mask;
    last_mask = mask;
    disp_ptr = frames[next_frame];
    next_frame ^= 1u;
}

static u8 Game_CheckBoard(u32 now)
{
    static u8 frames[2][8];
    static u8 next_frame;
    u8 pressed[8];
    uint64_t sample, target, frame;
    u8 phase;

    if (!Board_ReadPressed(pressed))
        return 0u;
    /* STM32 is little endian: the first row occupies the low byte. */
    memcpy(&sample, pressed, sizeof(sample));
    memcpy(&target, level_arr[curr_level].data, sizeof(target));
    if (sample != blocks.sample)
    {
        blocks.sample = sample;
        blocks.changed = now;
        blocks.pending = 1u;
    }
    if (blocks.pending && (sample == target || now - blocks.changed >= BLOCK_STABLE_MS))
    {
        Block_Check(target);
        blocks.pending = 0u;
        blocks.blink_started = now;
        blocks.phase = 2u;
    }
    if (!blocks.errors)
    {
        if (game_state == GAME_TIMED_EXPIRED)
            disp_ptr = level_arr[curr_level].data;
        else
            Game_ShowPuzzle(now - state_started);
        return sample == target;
    }

    phase = (u8)(((now - blocks.blink_started) / ERROR_BLINK_MS) & 1u);
    if (phase == blocks.phase && disp_ptr != level_arr[curr_level].data)
        return 0u;
    blocks.phase = phase;
    if (phase)
        frame = target & ~blocks.errors;
    else
        frame = target | blocks.errors;
    memcpy(frames[next_frame], &frame, sizeof(frame));
    disp_ptr = frames[next_frame];
    next_frame ^= 1u;
    return 0u;
}

static void Game_Enter(GameState state, u32 now)
{
    game_state = state;
    state_started = now;
    switch (state)
    {
    case GAME_SHOW_NUMBER:
    {
        u16 number = curr_level + 1u;
        Audio_CancelCountdown();
        memset(&blocks, 0, sizeof(blocks));
        timed_result = 0u;
        progress_val = 0u;
        MLED1 = MLED2 = 0u;
        digit_divisor = 1u;
        while (number / digit_divisor >= 10u)
            digit_divisor *= 10u;
        disp_ptr = image_arr[IMAG_INDEX_0 + number / digit_divisor];
        ledColor = level_arr[curr_level].color;
        break;
    }
    case GAME_CELEBRATE:
        disp_ptr = level_arr[curr_level].data;
        ledColor = level_arr[curr_level].color;
        Audio_PlayPass();
        break;
    case GAME_PLAY:
        Game_ShowPuzzle(0u);
        ledColor = level_arr[curr_level].color;
        break;
    case GAME_WAIT_CLEAR:
        disp_ptr = level_arr[curr_level].data;
        ledColor = level_arr[curr_level].color;
        break;
    case GAME_NUMBER_GAP:
        disp_ptr = image_arr[IMAG_INDEX_DARK];
        break;
    case GAME_TIMED_EXPIRED:
        /* Keep the puzzle playable after timeout; its grade is locked to E. */
        disp_ptr = level_arr[curr_level].data;
        ledColor = level_arr[curr_level].color;
        progress_val = 0u;
        MLED1 = MLED2 = 0u;
        Audio_PlayTimeout();
        break;
    case GAME_TIMED_INTRO:
        disp_ptr = image_arr[IMAG_INDEX_LIGHT];
        ledColor = level_arr[curr_level].color;
        progress_val = 100u;
        MLED1 = MLED2 = 1u;
        break;
    case GAME_TIMED_PLAY:
        last_countdown_second = 0u;
        Game_ShowPuzzle(0u);
        ledColor = level_arr[curr_level].color;
        progress_val = 100u;
        MLED1 = MLED2 = 1u;
        break;
    case GAME_RESULT:
        disp_ptr = image_arr[result_image];
        ledColor = level_arr[curr_level].color;
        progress_val = 0u;
        MLED1 = MLED2 = 0u;
        Audio_PlayResult();
        break;
    case GAME_COMPLETE:
        disp_ptr = image_arr[IMAG_INDEX_DARK];
        ledColor = NONE;
        progress_val = 0u;
        MLED1 = MLED2 = 0u;
        break;
    }
}

static void Game_Advance(u32 now)
{
    if (curr_level + 1u < level_count)
    {
        ++curr_level;
        WriteLevelSetting(curr_level);
        Game_Enter(GAME_SHOW_NUMBER, HAL_GetTick());
    }
    else
        Game_Enter(GAME_COMPLETE, now);
}

static void Game_Update(u32 now)
{
    u32 elapsed = now - state_started;
    u8 pressed[8];
    static const u8 colors[] = { RED, GREEN, YELLOW, BLUE };

    switch (game_state)
    {
    case GAME_SHOW_NUMBER:
        if (elapsed >= NUMBER_MS)
        {
            if (digit_divisor == 1u)
                Game_Enter(Game_IsTimedLevel() ? GAME_TIMED_INTRO : GAME_PLAY, now);
            else
            {
                digit_divisor /= 10u;
                Game_Enter(GAME_NUMBER_GAP, now);
            }
        }
        break;
    case GAME_NUMBER_GAP:
        if (elapsed >= NUMBER_GAP_MS)
        {
            /* Resume digit display without resetting the number or result flags. */
            disp_ptr = image_arr[IMAG_INDEX_0 +
                                 ((curr_level + 1u) / digit_divisor) % 10u];
            game_state = GAME_SHOW_NUMBER;
            state_started = now;
        }
        break;
    case GAME_TIMED_INTRO:
    {
        static u8 frames[2][8];
        static u8 next_frame;
        progress_val = ((elapsed / INTRO_BAR_BLINK_MS) & 1u) ? 0u : 100u;
        if (Rotate_Render(elapsed, frames[next_frame]))
            Game_Enter(GAME_TIMED_PLAY, now);
        else
        {
            disp_ptr = frames[next_frame];
            next_frame ^= 1u;
        }
        break;
    }
    case GAME_TIMED_PLAY:
        if (elapsed >= TIMED_LIMIT_MS)
        {
            timed_result = 1u;
            result_image = IMAG_INDEX_E;
            Game_Enter(GAME_TIMED_EXPIRED, now);
        }
        else
        {
            u32 remaining = TIMED_LIMIT_MS - elapsed;
            u32 seconds_left = (remaining + SECOND_MS - 1u) / SECOND_MS;

            /* Round up so a running timer never displays zero before expiry. */
            progress_val = (u8)((remaining * 100u +
                                TIMED_LIMIT_MS - 1u) / TIMED_LIMIT_MS);
            if (Game_CheckBoard(now))
            {
                timed_result = 1u;
                result_image = Game_Grade(elapsed);
                Game_Enter(GAME_CELEBRATE, now);
            }
            else if (seconds_left <= COUNTDOWN_SECONDS &&
                     seconds_left != last_countdown_second)
            {
                last_countdown_second = (u8)seconds_left;
                Audio_PlayCountdown();
            }
        }
        break;
    case GAME_TIMED_EXPIRED:
        if (Game_CheckBoard(now))
        {
            Game_Enter(GAME_CELEBRATE, now);
        }
        break;
    case GAME_RESULT:
        if (elapsed >= RESULT_MS)
            Game_Advance(now);
        break;
    case GAME_PLAY:
        if (Game_CheckBoard(now))
        {
            Game_Enter(GAME_CELEBRATE, now);
        }
        break;
    case GAME_CELEBRATE:
        if (elapsed >= PASS_MS)
            Game_Enter(GAME_WAIT_CLEAR, now);
        else
        {
            if (elapsed < PASS_BLINK_MS && (elapsed / BOARD_BLINK_MS) % 2u)
                disp_ptr = image_arr[IMAG_INDEX_DARK];
            else
                disp_ptr = level_arr[curr_level].data;
            ledColor = colors[(elapsed / COLOR_STEP_MS) % sizeof(colors)];
        }
        break;
    case GAME_WAIT_CLEAR:
        if (Board_ReadPressed(pressed) &&
            memcmp(pressed, image_arr[IMAG_INDEX_DARK], sizeof(pressed)) == 0)
        {
            if (timed_result)
                Game_Enter(GAME_RESULT, now);
            else
                Game_Advance(now);
        }
        break;
    case GAME_COMPLETE:
        break;
    }
}

static void Game_HandleKey(KeyEvt_t ev, u32 now)
{
    if (ev != KEY_EVT_NONE)
        debugData2 = (u32)ev;

    /* Keep the automatic clear-and-advance flow intact during a celebration. */
    if (game_state == GAME_CELEBRATE || game_state == GAME_WAIT_CLEAR ||
        game_state == GAME_RESULT)
        return;

    if (ev == KEY_EVT_LEFT_SHORT && curr_level > 0u)
    {
        --curr_level;
        Game_Enter(GAME_SHOW_NUMBER, now);
    }
    else if (ev == KEY_EVT_RIGHT_SHORT && curr_level + 1u < level_count)
    {
        ++curr_level;
        Game_Enter(GAME_SHOW_NUMBER, now);
    }
}

int main(void)
{
    HAL_Init();
    SystemClock_Config();
    EnableAllGpio();

    TIM17_Config();
    SM16208_Init();
    Display_ScanStop();
    SpeakerInit();
    KeyInit();

    levelSaved = ReadLevelSetting();
    curr_level = (levelSaved < level_count) ? levelSaved : 0u;
    Power_WaitForOn(0u);

    while (1)
    {
        KeyEvt_t ev = Key_GetEvent();

        if (ev == KEY_EVT_POWER_LONG)
        {
            debugData2 = (u32)ev;
            Display_ScanStop();
            Audio_PlayShutdown();
            HAL_TIM_Base_Stop_IT(&TIM16_Handler);
            __HAL_TIM_CLEAR_FLAG(&TIM16_Handler, TIM_FLAG_UPDATE);
            HAL_NVIC_ClearPendingIRQ(TIM16_IRQn);
            Power_WaitForOn(1u);
            continue;
        }

        if (rotate_active)
        {
            Rotate_Update(HAL_GetTick());
            continue;
        }

        if (debugData1 == 1)
        {
            debugData1 = 0;
            if (debugData2 < level_count)
                WriteLevelSetting((u16)debugData2);
        }
        else if (debugData1 == 2)
        {
            debugData1 = 0;
            Boot_Animation();
            Game_Enter(GAME_SHOW_NUMBER, HAL_GetTick());
        }
        else if (debugData1 == 3)
        {
            debugData1 = 0;
            Game_Enter(GAME_SHOW_NUMBER, HAL_GetTick());
        }
        else if (debugData1 == 4)
        {
            debugData1 = 0;
            Rotate_Start(HAL_GetTick());
        }

        powerKeyState = POWER_KEY_STATUS();
        leftKeyState = LEFT_KEY_STATUS();
        rightKeyState = RIGHT_KEY_STATUS();

        Game_HandleKey(ev, HAL_GetTick());
        Game_Update(HAL_GetTick());
    }
}

#define POWER_RELEASE_MS  30u
#define POWER_ON_HOLD_MS 1000u

static void Power_SleepWhileKey(GPIO_PinState level)
{
    HAL_SuspendTick();
    __disable_irq();
    SCB->ICSR = SCB_ICSR_PENDSTCLR_Msk;
    __HAL_GPIO_EXTI_CLEAR_IT(POWER_KEY_PIN);
    HAL_NVIC_ClearPendingIRQ(EXTI4_15_IRQn);

    /* A later edge pends the IRQ and wakes WFI even while PRIMASK is set. */
    if (POWER_KEY_STATUS() == level)
    {
        __DSB();
        HAL_PWR_EnterSTOPMode(PWR_LOWPOWERREGULATOR_ON, PWR_STOPENTRY_WFI);
    }

    __enable_irq();
    HAL_ResumeTick();
    if (__HAL_RCC_GET_SYSCLK_SOURCE() != RCC_SYSCLKSOURCE_STATUS_PLLCLK)
        SystemClock_Config();
}

static void Power_WaitForStableKey(GPIO_PinState level, u32 hold_ms)
{
    GPIO_PinState idle = (level == GPIO_PIN_SET) ? GPIO_PIN_RESET : GPIO_PIN_SET;

    for (;;)
    {
        u32 started;
        while (POWER_KEY_STATUS() != level)
            Power_SleepWhileKey(idle);

        started = HAL_GetTick();
        while (POWER_KEY_STATUS() == level)
        {
            if (HAL_GetTick() - started >= hold_ms)
                return;
            __WFI();
        }
    }
}

static void Power_WaitForOn(u8 wait_for_release)
{
    GPIO_InitTypeDef key = {0};
    key.Pin = POWER_KEY_PIN;
    key.Mode = GPIO_MODE_IT_RISING_FALLING;
    key.Pull = GPIO_PULLDOWN;
    HAL_GPIO_Init(POWER_KEY_GPIO, &key);
    HAL_NVIC_EnableIRQ(EXTI4_15_IRQn);

    if (wait_for_release)
        Power_WaitForStableKey(GPIO_PIN_RESET, POWER_RELEASE_MS);
    Power_WaitForStableKey(GPIO_PIN_SET, POWER_ON_HOLD_MS);

    HAL_NVIC_DisableIRQ(EXTI4_15_IRQn);
    CLEAR_BIT(EXTI->IMR1, POWER_KEY_PIN);
    __HAL_GPIO_EXTI_CLEAR_IT(POWER_KEY_PIN);
    HAL_NVIC_ClearPendingIRQ(EXTI4_15_IRQn);

    Key_Detect_Init();
    Key_ConsumePowerPress();
    TIM16_Config();

    rotate_active = 0u;
    disp_ptr = image_arr[IMAG_INDEX_DARK];
    Audio_Start();
    Boot_Animation();
    Game_Enter(GAME_SHOW_NUMBER, HAL_GetTick());
}

/**
 * @brief System Clock Configuration
 * @retval None
 */
void SystemClock_Config(void)
{
    RCC_OscInitTypeDef RCC_OscInitStruct = {0};
    RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

    /** Configure the main internal regulator output voltage
     */
    HAL_PWREx_ControlVoltageScaling(PWR_REGULATOR_VOLTAGE_SCALE1);

    /** Initializes the RCC Oscillators according to the specified parameters
     * in the RCC_OscInitTypeDef structure.
     */
    RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSI;
    RCC_OscInitStruct.HSIState = RCC_HSI_ON;
    RCC_OscInitStruct.HSIDiv = RCC_HSI_DIV1;
    RCC_OscInitStruct.HSICalibrationValue = RCC_HSICALIBRATION_DEFAULT;
    RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
    RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSI;
    RCC_OscInitStruct.PLL.PLLM = RCC_PLLM_DIV1;
    RCC_OscInitStruct.PLL.PLLN = 8;
    RCC_OscInitStruct.PLL.PLLP = RCC_PLLP_DIV2;
    RCC_OscInitStruct.PLL.PLLR = RCC_PLLR_DIV2;
    if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
    {
        Error_Handler();
    }

    /** Initializes the CPU, AHB and APB buses clocks
     */
    RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_SYSCLK | RCC_CLOCKTYPE_PCLK1;
    RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
    RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
    RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV1;

    if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_2) != HAL_OK)
    {
        Error_Handler();
    }
}


void Error_Handler(void)
{
    /* USER CODE BEGIN Error_Handler_Debug */
    /* User can add his own implementation to report the HAL error return state */
    __disable_irq();
    while (1)
    {
    }
    /* USER CODE END Error_Handler_Debug */
}


