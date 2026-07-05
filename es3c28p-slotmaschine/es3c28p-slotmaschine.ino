#include <Arduino.h>
#include "Wire.h"
#include "es8311.h"
#include "Audio.h"
#include <lvgl.h>
#include <TFT_eSPI.h>
#include "FS.h"
#include "SD_MMC.h"

// --- Hardware Pins ---
#define I2C_SDA GPIO_NUM_16
#define I2C_SCL GPIO_NUM_15
#define I2C_SPEED 400000

#define I2S_BCK GPIO_NUM_5
#define I2S_WS GPIO_NUM_7
#define I2S_DOUT GPIO_NUM_8
#define I2S_MCK GPIO_NUM_4
#define AP_ENABLE GPIO_NUM_1

#define SD_SCK          GPIO_NUM_38
#define SD_CMD          GPIO_NUM_40
#define SD_D0           GPIO_NUM_39
#define SD_D1           GPIO_NUM_41
#define SD_D2           GPIO_NUM_48
#define SD_D3           GPIO_NUM_47

#define SCREEN_WIDTH 320
#define SCREEN_HEIGHT 240

// Touch Pins
#define TOUCH_FT6336_INT GPIO_NUM_0
#define TOUCH_FT6336_RST GPIO_NUM_3
#define TOUCH_I2C_ADDR 0x38

Audio audio;
ES8311 codec;
TFT_eSPI tft = TFT_eSPI();

int aktuellerTitel = 0;
bool isPlaying = false;
volatile int sound_demanded = 0;

// Touch-Variablen
int touch_last_x = 0;
int touch_last_y = 0;

// --- LVGL Puffer im PSRAM (Double Buffering) ---
static lv_disp_draw_buf_t draw_buf;
lv_color_t *buf1 = NULL;
lv_color_t *buf2 = NULL;

// Mutex für Thread-Sicherheit zwischen LVGL and Audio-Task
SemaphoreHandle_t audioMutex;

// --- TFT_eSPI FLUSH TREIBER FÜR LVGL ---
void my_disp_flush(lv_disp_drv_t *disp, const lv_area_t *area, lv_color_t *color_p) {
  tft.setAddrWindow(area->x1, area->y1, area->x2 - area->x1 + 1, area->y2 - area->y1 + 1);
  tft.pushColors((uint16_t *)&color_p->full, (area->x2 - area->x1 + 1) * (area->y2 - area->y1 + 1), true);
  lv_disp_flush_ready(disp);
}

// --- TOUCH TREIBER ---
void touch_init() {
  pinMode(TOUCH_FT6336_INT, INPUT);
  pinMode(TOUCH_FT6336_RST, OUTPUT);
  digitalWrite(TOUCH_FT6336_RST, LOW);
  delay(10);
  digitalWrite(TOUCH_FT6336_RST, HIGH);
  delay(50);
}

bool touch_touched() {
  uint8_t data[5];
  Wire.beginTransmission(TOUCH_I2C_ADDR);
  Wire.write(0x02);
  if (Wire.endTransmission(false) != 0) return false;

  Wire.requestFrom((uint8_t)TOUCH_I2C_ADDR, (uint8_t)5);
  if (Wire.available() >= 5) {
    for (int i = 0; i < 5; i++) data[i] = Wire.read();
    int punkte = data[0] & 0x0F;
    if (punkte > 0 && punkte <= 2) {
      int raw_x = ((data[1] & 0x0F) << 8) | data[2];
      int raw_y = ((data[3] & 0x0F) << 8) | data[4];
      touch_last_x = map(raw_y, 0, 320, 0, 240 - 1);
      touch_last_y = map(raw_x, 0, 240, 0, 320 - 1);
      return true;
    }
  }
  return false;
}

void my_touchpad_read(lv_indev_drv_t *indev_driver, lv_indev_data_t *data) {
  if (touch_touched()) {
    data->state = LV_INDEV_STATE_PR;
    data->point.x = map(touch_last_x, 0, 240, 0, SCREEN_WIDTH - 1);
    data->point.y = map((320 - 1) - touch_last_y, 0, 320, 0, SCREEN_HEIGHT - 1);
  } else {
    data->state = LV_INDEV_STATE_REL;
  }
}

// --- Slotmaschinen Variablen & Grafiken ---
LV_IMG_DECLARE(smbg); // Hintergrund 320x240
lv_obj_t *img_bg = NULL;

LV_IMG_DECLARE(sieb); // Alle Icons 41x41 Pixel
LV_IMG_DECLARE(beer);
LV_IMG_DECLARE(kirsch);
LV_IMG_DECLARE(oran);
LV_IMG_DECLARE(pflau);
LV_IMG_DECLARE(zitr);

const lv_img_dsc_t* slot_symbols[6] = {
  &sieb,
  &beer,
  &kirsch,
  &oran,
  &pflau,
  &zitr
};

lv_obj_t *reel_window[3];
lv_obj_t *reel_container[3];

lv_obj_t *btn_spin;
lv_obj_t *label_status;

const int num_symbols = 6;
const int ICON_STEP_Y = 50; // Höhe eines skalierten Icons im Raster

bool is_spinning = false;
int win_probability = 16; // 0-100%
int target_r1, target_r2, target_r3;

// Erlaubt es LVGL, die Deckkraft (Opacity) des Overlays zu steuern
static void anim_flash_cb(void * var, int32_t v) {
  lv_obj_set_style_bg_opa((lv_obj_t *)var, v, 0);
}


// --- Sound-Trigger ---
void play_spin_sound() { sound_demanded = 1; }
void play_win_sound() { sound_demanded = 2; }
void play_lose_sound() { sound_demanded = 3; }
void play_jackpot_sound() { sound_demanded = 4; }

static void flash_ready_del_cb(lv_anim_t * a) {
  if (a->var != NULL) {
    lv_obj_del((lv_obj_t *)a->var);
  }
}

// --- Gewinnprüfung mit Jackpot-Effekt ---
void check_result() {
  if (target_r1 == target_r2 && target_r2 == target_r3) {
    
    // Prüfen, ob der Gewinn die drei Siebenen sind (Symbol Index 0)
    if (target_r1 == 0) {
      lv_label_set_text(label_status, "!!! JACKPOT !!!");
      play_jackpot_sound();
      
      // 1. Ein bildschirmfüllendes Overlay erstellen
      lv_obj_t * flash_overlay = lv_obj_create(lv_scr_act());
      lv_obj_set_size(flash_overlay, SCREEN_WIDTH, SCREEN_HEIGHT);
      lv_obj_align(flash_overlay, LV_ALIGN_CENTER, 0, 0);
      
      lv_obj_set_style_bg_color(flash_overlay, lv_color_make(255, 215, 0), 0); 
      lv_obj_set_style_border_width(flash_overlay, 0, 0);
      lv_obj_set_style_radius(flash_overlay, 0, 0);
      
      // 2. Blitzi-Animation einrichten (Kompatibel mit LVGL 8.2.0)
      lv_anim_t a_flash;
      lv_anim_init(&a_flash);
      lv_anim_set_var(&a_flash, flash_overlay);
      lv_anim_set_values(&a_flash, LV_OPA_TRANSP, LV_OPA_60);
      lv_anim_set_exec_cb(&a_flash, anim_flash_cb);
      lv_anim_set_time(&a_flash, 150);                        
      lv_anim_set_playback_time(&a_flash, 150);               
      lv_anim_set_repeat_count(&a_flash, 5);                 
      
      // Unter LVGL 8 nutzen wir die normale Ready-Callback für das Löschen:
      lv_anim_set_ready_cb(&a_flash, flash_ready_del_cb);
      
      lv_anim_start(&a_flash);
    } else {
      lv_label_set_text(label_status, "GEWONNEN !");
      play_win_sound();
    }
    
  } else {
    lv_label_set_text(label_status, "Noch einmal!");
    play_lose_sound();
  }
  
  lv_obj_clear_state(btn_spin, LV_STATE_DISABLED);
  is_spinning = false;
}







static void anim_ready_cb(lv_anim_t * a) {
  if (a->var == reel_container[2]) {
    check_result();
  }
}

static void anim_reel_cb(void * var, int32_t v) {
  lv_obj_set_y((lv_obj_t *)var, v);
}




// --- SPIN BUTTON EVENT ---
static void spin_btn_event_cb(lv_event_t * e) {
  lv_event_code_t code = lv_event_get_code(e);
  if(code == LV_EVENT_CLICKED && !is_spinning) {
    is_spinning = true;
    lv_label_set_text(label_status, "Dreht...");
    lv_obj_add_state(btn_spin, LV_STATE_DISABLED);
    
    play_spin_sound();

    // Gewinn-Logik
    int dice = random(1, 101);
    if (dice <= win_probability) {
      int lucky_symbol = random(0, num_symbols);
      target_r1 = lucky_symbol;
      target_r2 = lucky_symbol;
      target_r3 = lucky_symbol;
    } else {
      do {
        target_r1 = random(0, num_symbols);
        target_r2 = random(0, num_symbols);
        target_r3 = random(0, num_symbols);
      } while (target_r1 == target_r2 && target_r2 == target_r3);
    }

    lv_anim_t a;
    
    // --- WALZE 1 ---
    // Wir setzen die Walze vor dem Drehen hart auf 0.
    // Das Symbol 0 ist oben, Symbol 1 ist in der Mitte.
    lv_obj_set_y(reel_container[0], 0);
    int offset_r1 = (target_r1 - 1 + num_symbols) % num_symbols;
    // Wir drehen 3 volle Runden plus den Versatz zum Ziel
    int32_t end_y1 = - (num_symbols * ICON_STEP_Y * 3) - (offset_r1 * ICON_STEP_Y+2);
    
    lv_anim_init(&a);
    lv_anim_set_var(&a, reel_container[0]);
    lv_anim_set_values(&a, 0, end_y1);
    lv_anim_set_exec_cb(&a, anim_reel_cb);
    lv_anim_set_time(&a, 1800);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);

    // --- WALZE 2 ---
    lv_obj_set_y(reel_container[1], 0);
    int offset_r2 = (target_r2 - 1 + num_symbols) % num_symbols;
    // 5 volle Runden für den zeitlichen Versatz
    int32_t end_y2 = - (num_symbols * ICON_STEP_Y * 5) - (offset_r2 * ICON_STEP_Y+2);
    
    lv_anim_set_var(&a, reel_container[1]);
    lv_anim_set_values(&a, 0, end_y2);
    lv_anim_set_time(&a, 2500);
    lv_anim_start(&a);

    // --- WALZE 3 ---
    lv_obj_set_y(reel_container[2], 0);
    int offset_r3 = (target_r3 - 1 + num_symbols) % num_symbols;
    // 7 volle Runden
    int32_t end_y3 = - (num_symbols * ICON_STEP_Y * 7) - (offset_r3 * ICON_STEP_Y+2);
    
    lv_anim_set_var(&a, reel_container[2]);
    lv_anim_set_values(&a, 0, end_y3);
    lv_anim_set_time(&a, 3200);
    lv_anim_set_ready_cb(&a, anim_ready_cb);
    lv_anim_start(&a);
  }
}

// --- UI Erstellung ---
void create_slot_machine_ui() {
  //lv_obj_set_style_bg_color(lv_scr_act(), lv_color_make(30, 30, 30), 0);
  // Hintergrundbild laden
  img_bg = lv_img_create(lv_scr_act());
  lv_img_set_src(img_bg, &smbg);
  lv_obj_align(img_bg, LV_ALIGN_CENTER, 0, 0);

  // Status
  label_status = lv_label_create(lv_scr_act());
  lv_label_set_text(label_status, "START zum Spielen!");
  lv_obj_set_style_text_color(label_status, lv_color_white(), 0);
  lv_obj_align(label_status, LV_ALIGN_BOTTOM_MID, 0, -7);

  int reel_width = 80;          
  int reel_window_height = 165; // Zeigt exakt 3 Reihen untereinander (3 * 41)
  int reel_gap = 84;            
  int y_offset = -20;           

  for (int r = 0; r < 3; r++) {
    // 1. Großes Sichtfenster
    reel_window[r] = lv_obj_create(lv_scr_act());
    lv_obj_set_size(reel_window[r], reel_width, reel_window_height);
    lv_obj_align(reel_window[r], LV_ALIGN_CENTER, (r - 1) * reel_gap, y_offset);
    lv_obj_set_style_bg_color(reel_window[r], lv_color_black(), 0);
    lv_obj_set_style_border_width(reel_window[r], 2, 0);
    lv_obj_set_style_border_color(reel_window[r], lv_color_make(180, 180, 180), 0);
    lv_obj_set_style_clip_corner(reel_window[r], true, 0); 
    lv_obj_clear_flag(reel_window[r], LV_OBJ_FLAG_SCROLLABLE);

    // 2. Langer Bildcontainer
    reel_container[r] = lv_obj_create(reel_window[r]);
    lv_obj_set_size(reel_container[r], LV_PCT(100), ICON_STEP_Y * num_symbols * 10);
    
    // Startet sauber bei 0. Im Ruhezustand (Y = 0) steht Symbol 0 oben, Symbol 1 in der Mitte.
    lv_obj_set_pos(reel_container[r], 0, 2);
    
    lv_obj_set_style_bg_opa(reel_container[r], LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(reel_container[r], 0, 0);
    lv_obj_set_style_pad_all(reel_container[r], 0, 0);
    lv_obj_clear_flag(reel_container[r], LV_OBJ_FLAG_SCROLLABLE);

    // 3. Bilder sequentiell in den Container laden
    for (int i = 0; i < num_symbols * 10; i++) {
      lv_obj_t *img = lv_img_create(reel_container[r]);
      
      lv_img_set_src(img, slot_symbols[i % num_symbols]);
      
      lv_img_set_pivot(img, 0, 0);     
      
      lv_obj_align(img, LV_ALIGN_TOP_MID, 0, (i * ICON_STEP_Y));
    }
  }

  // SPIN Button
  btn_spin = lv_btn_create(lv_scr_act());
  lv_obj_set_size(btn_spin, 50, 50);
  lv_obj_align(btn_spin, LV_ALIGN_BOTTOM_MID, 127, -10);
  lv_obj_add_event_cb(btn_spin, spin_btn_event_cb, LV_EVENT_ALL, NULL);
  lv_obj_move_foreground(btn_spin);

  lv_obj_set_style_bg_opa(btn_spin, LV_OPA_TRANSP, 0);     // Hintergrund komplett transparent
  lv_obj_set_style_shadow_width(btn_spin, 0, 0);          // Schatten entfernen
  lv_obj_set_style_border_width(btn_spin, 0, 0);

  // --- MITTLERER GEWINNRAHMEN ---
  lv_obj_t * win_frame = lv_obj_create(lv_scr_act());
  
  // Breite: Deckt alle 3 Walzen ab (ca. 250 Pixel), Höhe: Genau ein Symbol (50 Pixel)
  lv_obj_set_size(win_frame, 270, 50); 
  
  // Perfekt in der Mitte ausrichten (mit dem gleichen Y-Offset wie deine Walzen-Fenster)
  lv_obj_align(win_frame, LV_ALIGN_CENTER, 0, -18); 
  
  // Hintergrund komplett transparent machen
  lv_obj_set_style_bg_opa(win_frame, LV_OPA_TRANSP, 0);
  
  // Einen dünnen Rahmen in leichtem Gelb/Gold hinzufügen (z.B. 2 Pixel dick)
  lv_obj_set_style_border_width(win_frame, 2, 0);
  lv_obj_set_style_border_color(win_frame, lv_color_make(240, 220, 130), 0); // Schönes, sanftes Goldgelb
  
  // Abrundung (Radius) und Schatten entfernen, damit es eine klare Linie ist
  lv_obj_set_style_radius(win_frame, 6, 0); // Leicht abgerundete Ecken für die Optik
  lv_obj_set_style_shadow_width(win_frame, 0, 0);
  
  // Klicks durchlassen, damit der Rahmen die Touch-Bedienung nicht stört
  lv_obj_clear_flag(win_frame, LV_OBJ_FLAG_CLICKABLE);









}









// --- BACKGROUND-TASK FÜR AUDIO-STREAM ---
void audioTask(void *pvParameters) {
  while (1) {
    if (sound_demanded != 0) {
      if (xSemaphoreTake(audioMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        audio.stopSong();
        
        if (sound_demanded == 1) {
          audio.connecttoFS(SD_MMC, "/spin.wav");
        }
        else if (sound_demanded == 2) {
          audio.connecttoFS(SD_MMC, "/win.wav");
        }
        else if (sound_demanded == 3) {
          audio.connecttoFS(SD_MMC, "/lose.wav");
        }
        else if (sound_demanded == 4) {
          audio.connecttoFS(SD_MMC, "/jackpot.wav"); // Neu hinzugefügt
        }

        sound_demanded = 0; 
        xSemaphoreGive(audioMutex);
      }
    }

    if (xSemaphoreTake(audioMutex, pdMS_TO_TICKS(5)) == pdTRUE) {
      audio.loop();
      xSemaphoreGive(audioMutex);
    }
    
    delay(2);
  }
}

// --- SETUP ---
void setup() {
  Serial.begin(115200);
  delay(1000);

  audioMutex = xSemaphoreCreateMutex();
  
  SD_MMC.setPins(SD_SCK, SD_CMD, SD_D0, SD_D1, SD_D2, SD_D3);
  if (!SD_MMC.begin("/sdcard", false, false, 20000)) { 
    Serial.println("SD-Karte nicht gemountet!");
  }

  buf1 = (lv_color_t *)ps_malloc(SCREEN_WIDTH * SCREEN_HEIGHT * sizeof(lv_color_t));
  buf2 = (lv_color_t *)ps_malloc(SCREEN_WIDTH * SCREEN_HEIGHT * sizeof(lv_color_t));

  if (buf1 == NULL || buf2 == NULL) {
    buf1 = (lv_color_t *)malloc(SCREEN_WIDTH * 10 * sizeof(lv_color_t));
    lv_disp_draw_buf_init(&draw_buf, buf1, NULL, SCREEN_WIDTH * 10);
  } else {
    lv_disp_draw_buf_init(&draw_buf, buf1, buf2, SCREEN_WIDTH * SCREEN_HEIGHT);
  }

  tft.begin();
  tft.setRotation(1); 

  Wire.begin(I2C_SDA, I2C_SCL, I2C_SPEED);

  if (codec.begin(&Wire, 0x18)) {
    codec.setSampleRate(44100);
    codec.setVolume(85); 
  }

  audio.setPinout(I2S_BCK, I2S_WS, I2S_DOUT, I2S_MCK);
  audio.setVolume(3); 

  pinMode(AP_ENABLE, OUTPUT);
  digitalWrite(AP_ENABLE, LOW);

  xTaskCreatePinnedToCore(audioTask, "AudioTask", 4096, NULL, 5, NULL, 0);

  touch_init();
  lv_init();

  static lv_disp_drv_t disp_drv;
  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res = SCREEN_WIDTH;
  disp_drv.ver_res = SCREEN_HEIGHT;
  disp_drv.flush_cb = my_disp_flush;
  disp_drv.draw_buf = &draw_buf;
  lv_disp_drv_register(&disp_drv);

  static lv_indev_drv_t indev_drv;
  lv_indev_drv_init(&indev_drv);
  indev_drv.type = LV_INDEV_TYPE_POINTER;
  indev_drv.read_cb = my_touchpad_read;
  lv_indev_drv_register(&indev_drv);

  create_slot_machine_ui();
}

void loop() {
  lv_timer_handler(); 
  delay(5);
}