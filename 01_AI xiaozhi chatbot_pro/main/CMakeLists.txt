 idf_component_register(SRCS "main.c" "./button/xiaozhi_button.c" "./internet/xiaozhi_wifi.c" "./display/xiaozhi_lcd.c" "./display/xiaozhi_display.c" "./display/xiaozhi_lvgl_pro.c" "./internet/xiaozhi_active.c" "./audio/xiaozhi_hard_codec.c" "./audio/xiaozhi_sr.c" "./audio/xiaozhi_opus_encoder.c" "./audio/xiaozhi_opus_decoder.c" "./audio/xiaozhi_music.c" "./internet/xiaozhi_ws.c" "./assets/wallpaper_320x240.c"
                    INCLUDE_DIRS "." "./button" "./internet" "./display" "./common" "./audio" "./pre_data"
                    EMBED_FILES "assets/3_96.gif" "assets/1_96.gif")
