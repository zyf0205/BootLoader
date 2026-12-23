#ifndef __LED_SIM_H
#define __LED_SIM_H
typedef enum { LED_OFF = 0, LED_ON, LED_BLINK_SLOW, LED_BLINK_FAST } led_state_t;
void Led_Init(void);
void Led_Set(led_state_t state);
void Led_Toggle(void);
void Led_Tick(void);
#endif
