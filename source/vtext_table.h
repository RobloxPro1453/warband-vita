/*
 * vtext_table.h - the port's own text overrides (Vita button names).
 *
 * Only our new texts live here; the game's files are never shipped or edited.
 * vtext.c builds merged copies under ux0:data/warband/vtext/ at runtime.
 *
 * kind:
 *   VT_UI   -> patch/languages/<lang>/ui.csv      (streamed copy, rows replaced in place)
 *   VT_HINT -> patch/languages/<lang>/hints.csv   (streamed copy, text NULL = drop the line)
 *   VT_MOD  -> patch/Modules/Native/languages/<lang>/ui.csv
 *              The Android engine only ever opens {hints,ui,uimain}.csv in a language folder,
 *              but every module string (str_*) and dialog line (dlga_*) is looked up by id in
 *              the same Language_Manager table (Game_string::get_text, Sentence::get_text), and
 *              a later csv row wins over an earlier one. So module overrides are plain
 *              "id|text" rows in that generated file; strings.txt/conversation.txt stay untouched.
 *              For non-English languages the file also carries the module's own translation
 *              csvs (dialogs.csv, game_strings.csv, ...), which the engine never loads otherwise.
 *
 * Rules for texts: no '|', no line breaks, must not start or end with '"' (the engine strips
 * one quote at each end), ASCII punctuation only (the font has no typographic quotes/dashes).
 */
#ifndef VTEXT_TABLE_H
#define VTEXT_TABLE_H

enum { VT_UI = 0, VT_HINT = 1, VT_MOD = 2 };

struct vtext_row {
    unsigned char kind;
    const char *lang;
    const char *key;
    const char *text; /* NULL: drop the line */
};

static const struct vtext_row vtext_rows[] = {
    /* ---------------- patch/languages/en/ui.csv ---------------- */
    /* Options rows repurposed by options_patch.c */
    { VT_UI, "en", "ui_report_shot_difficulty", "Front Touch Screen" },
    { VT_UI, "en", "ui_report_experience", "Türkçe (Turkish)" },
    { VT_UI, "tr", "ui_report_shot_difficulty", "Ön Dokunmatik Ekran" },
    { VT_UI, "en", "ui_report_damage", "High Quality Textures" },
    { VT_UI, "tr", "ui_report_damage", "Yüksek Kalite Doku" },
    { VT_UI, "en", "ui_report_casualties", "Cheats" },
    { VT_UI, "tr", "ui_report_casualties", "Hileler" },
    /* main menu: the Turkish labels overflow the menu panel */
    { VT_UI, "tr", "ui_start_tutorial", "Eğitim" },
    { VT_UI, "tr", "ui_start_a_new_game", "Yeni Oyun" },
    { VT_UI, "tr", "ui_restore_a_saved_game", "Oyun Yükle" },
    { VT_UI, "tr", "ui_report_experience", "Türkçe" },
    { VT_UI, "en", "ui_mouse_sensitivity", "Stick Sensitivity:" },
    { VT_UI, "en", "ui_invert_mouse_y_axis", "Invert Stick Y Axis" },
    { VT_UI, "en", "ui_by_mouse_movement", "By right stick movement" },
    { VT_UI, "en", "ui_by_inverse_mouse_movement", "By inverse right stick movement" },
    { VT_UI, "en", "ui_by_keyboard", "By left stick movement" },
    { VT_UI, "en", "ui_tutorial_face_generator", "Adjust your character's face using the buttons and the sliders. To rotate the head, use the right stick." },
    { VT_UI, "en", "ui_edit_face", "Edit face" },
    { VT_UI, "en", "ui_tutorial_character_generation", "Now enter your name and distribute your attribute, skill and weapon points. You can select the various elements on the screen to learn how each one will affect your character." },
    { VT_UI, "en", "ui_click_left_button_to_cancel_wait", "Waiting... (Press Cross to return)" },
    { VT_UI, "en", "ui_tutorial_inventory", "This is the trade screen. Press Square to quickly buy or sell the highlighted item." },
    { VT_UI, "en", "ui_set_default_keys", "Set default buttons" },
    { VT_UI, "en", "ui_press_a_key", "Press a button" },
    { VT_UI, "en", "ui_no_key_assigned", "No button assigned" },
    { VT_UI, "en", "ui_press_left_mouse_button_to_continue", "Press Cross to continue..." },
    { VT_UI, "en", "ui_click_button_to_view_note", "Select a link to view the notes" },
    { VT_UI, "en", "ui_click_to_view_notes", "Select to view notes" },
    { VT_UI, "en", "ui_change_directx_explanation", "The render method cannot be changed on this system." },
    { VT_UI, "en", "ui_is_version_compatible", "Compatible games only" },

    /* ---------------- patch/languages/tr/ui.csv ---------------- */
    { VT_UI, "tr", "ui_mouse_sensitivity", "Analog Hassasiyeti:" },
    { VT_UI, "tr", "ui_invert_mouse_y_axis", "Analog Y Eksenini Ters Çevir:" },
    { VT_UI, "tr", "ui_by_mouse_movement", "Sağ analog hareketine göre" },
    { VT_UI, "tr", "ui_by_inverse_mouse_movement", "Sağ analog hareketinin tersine göre" },
    { VT_UI, "tr", "ui_by_keyboard", "Sol analog hareketine göre" },
    { VT_UI, "tr", "ui_tutorial_face_generator", "Düğmeler ve ayar çubuklarıyla karakterinizin yüzünü değiştirin. Başı döndürmek için sağ analogu kullanın." },
    { VT_UI, "tr", "ui_tutorial_character_generation", "Şimdi adınızı girip özellik, yetenek ve silah hüneri puanlarını dağıtın. Ekrandaki ögeleri seçerek her birinin karakterinizi nasıl etkileyeceğini öğrenebilirsiniz." },
    { VT_UI, "tr", "ui_click_left_button_to_cancel_wait", "Bekleme modunda... (Çıkmak için Çarpı tuşuna basın)" },
    { VT_UI, "tr", "ui_tutorial_inventory", "Burası ticaret ekranı. Seçili eşyayı hızlıca almak ya da satmak için Kare tuşuna basın." },
    { VT_UI, "tr", "ui_press_left_mouse_button_to_continue", "Devam etmek için Çarpı tuşuna basın..." },
    { VT_UI, "tr", "ui_click_button_to_view_note", "Bilgi için bir bağlantı seçin." },
    { VT_UI, "tr", "ui_click_to_view_notes", "Notları görmek için seçin" },
    { VT_UI, "tr", "ui_change_directx_explanation", "Bu sistemde çizim yöntemi değiştirilemez." },

    /* ---------------- patch/languages/<lang>/hints.csv ---------------- */
    /* module.ini num_hints = 11; the loading screen shows hint_(rand % 11 + 1). */
    { VT_HINT, "en", "hint_3", "You can wait on the world map by holding down Circle." },
    { VT_HINT, "en", "hint_8", "To quickly buy and sell items in the inventory window, press Square." },
    { VT_HINT, "en", "hint_10", "You can leave any location instantly by pressing SELECT." },
    { VT_HINT, "en", "hint_11", "You can press SELECT+Up to zoom in while aiming at distant enemies." },
    /* tr/hints.csv is the PC file: its numbering differs from en (extra crossbow hint at 1,
       Backspace hint at 9, hint_12). Realign every key to the en content. */
    { VT_HINT, "tr", "hint_1", "Sol ya da sağ yön tuşuyla emir menüsünü açabilirsiniz. Sağ yön tuşunu basılı tutup bırakarak askerlerinize bir noktaya gitmelerini emredebilirsiniz." },
    { VT_HINT, "tr", "hint_3", "Haritada beklemek için Daire tuşunu basılı tutabilirsiniz." },
    { VT_HINT, "tr", "hint_8", "Envanter penceresinde eşyaları hızlıca alıp satmak için Kare tuşuna basın." },
    { VT_HINT, "tr", "hint_9", "Bir şehirde ya da kalede kalırken askerlerinize yarım maaş ödersiniz. Kalede garnizon olarak bıraktığınız askerlere de yarım maaş ödersiniz." },
    { VT_HINT, "tr", "hint_10", "SELECT tuşuna basarak herhangi bir yerden hemen çıkabilirsiniz." },
    { VT_HINT, "tr", "hint_11", "Uzaktaki düşmanlara nişan alırken SELECT+Yukarı ile görüntüyü yakınlaştırabilirsiniz." },
    { VT_HINT, "tr", "hint_12", NULL },

    /* ---------------- module strings (strings.txt ids), en ---------------- */
    { VT_MOD, "en", "str_credits_1", "Mount&Blade: Warband^Copyright 2008-2014 Taleworlds Entertainment^^PS Vita Port " PORT_VERSION " by ShadowKing^Contributors: RobloxPro1453^Testing: u/imtru9989" },
    { VT_MOD, "tr", "str_credits_1", "Mount&Blade: Warband Copyright 2008-2010 Taleworlds Entertainment^^PS Vita Port " PORT_VERSION ": ShadowKing^Katkıda bulunanlar: RobloxPro1453^Test: u/imtru9989" },
    { VT_MOD, "en", "str_msg_battle_won", "Battle won! Press SELECT to leave..." },
    { VT_MOD, "en", "str_tutorial_map1", "You are now viewing the overland map. Move your cursor anywhere on the map with the left stick and press Cross to move your party to that location, enter the selected town, or pursue the selected party. Time will pause on the overland map if your party is not moving, waiting or resting. To wait anywhere simply press and hold down Circle." },
    { VT_MOD, "en", "str_tutorial_failed", "You have been beaten this time, but don't worry. Follow the instructions carefully and you'll do better next time. Press SELECT to return to the menu where you can retry this tutorial." },
    { VT_MOD, "en", "str_tutorial_1_msg_1", "In this tutorial you will learn the basics of movement and combat. In Mount&Blade: Warband, you use the right stick to control where you are looking, and the left stick to move. Your first task in the training is to locate the yellow flag in the room and move over it. You can press SELECT at any time to quit this tutorial or to exit any other area in the game. Go to the yellow flag now." },
    { VT_MOD, "en", "str_tutorial_1_msg_2", "Well done. Next we will cover attacking with weapons. For the purposes of this tutorial you have been equipped with bow and arrows, a sword and a shield. You can draw different weapons from your weapon slots with SELECT+R. Pressing SELECT+R pulls out your next weapon, and pressing SELECT+L pulls out your shield. If you are already holding a shield, pressing SELECT+L will put your shield away instead. Try changing your wielded equipment with these buttons now. When you are ready, go to the yellow flag to move on to your next task." },
    { VT_MOD, "en", "str_tutorial_1_msg_3", "Excellent. The next part of this tutorial covers attacking with melee weapons. You attack with your currently wielded weapon by using R. Press and hold the button to ready an attack, then release the button to strike. If you hold down R for a while before releasing, your attack will be more powerful. Now draw your sword and destroy the four dummies in the room." },
    { VT_MOD, "en", "str_tutorial_1_msg_5", "As you see, there is an archery target on the far side of the room. Your next task is to use your bow to put three arrows into that target. Press and hold down R to notch an arrow. You can then fire the arrow by releasing R. Note the targeting reticule in the centre of your screen, which shows you the accuracy of your shot. In order to achieve optimal accuracy, let fly your arrow when the reticule is at its smallest. Try to shoot the target now." },
    { VT_MOD, "en", "str_tutorial_1_msg_6", "Well done! You've learned the basics of moving and attacking. With a little bit of practice you will soon master them. In the second tutorial you can learn more advanced combat skills and face armed opponents. You can press SELECT at any time to return to the tutorial menu." },
    { VT_MOD, "en", "str_tutorial_2_msg_1", "This tutorial will teach you how to defend yourself with a shield and how to battle armed opponents. For the moment you are armed with nothing but a shield. Your task is not to attack, but to successfully protect yourself from harm with your shield. There is an armed opponent waiting for you in the next room. He will try his best to knock you unconscious, while you must protect yourself with your shield by pressing and holding L. Go into the next room now to face your opponent. Remember that you can press SELECT at any time to quit this tutorial or to exit any other area in the game." },
    { VT_MOD, "en", "str_tutorial_2_msg_2", "Press and hold down L to raise your shield. Try to remain standing for twenty seconds. You have {reg3} seconds to go." },
    { VT_MOD, "en", "str_tutorial_2_msg_4", "Defend yourself from arrows by raising your shield with L. Try to remain standing for twenty seconds. You have {reg3} seconds to go." },
    { VT_MOD, "en", "str_tutorial_2_msg_6", "In the default configuration, Triangle is used for non-violent interaction with objects and humans in the gameworld. To pick up the sword on the altar, look at it and press Triangle when you see the word 'Equip'." },
    { VT_MOD, "en", "str_tutorial_2_msg_9", "Congratulations! You have now learned how to defend yourself with a shield and even had your first taste of combat with armed opponents. Give it a bit more practice and you'll soon be a renowned swordsman. The next tutorial covers directional defence, which is one of the most important elements of Mount&Blade: Warband combat. You can press SELECT at any time to return to the tutorial menu." },
    { VT_MOD, "en", "str_tutorial_3_msg_1", "This tutorial is intended to give you an overview of parrying and defence without a shield. Parrying attacks with your weapon is a little bit more difficult than blocking them with a shield. When you are defending with a weapon, you are only protected from one direction, the direction in which your weapon is set. If you are blocking upwards, you will parry any overhead swings coming against you, but you will not stop thrusts or attacks to your sides. Either of these attacks would still be able to hit you. That's why, in order to survive without a shield, you must learn directional defence. Go pick up the quarterstaff now by pressing Triangle to begin practice." },
    { VT_MOD, "en", "str_tutorial_3_msg_2", "By default, the direction in which you defend (by pressing and holding L) is determined by the attack direction of your closest opponent. For example, if your opponent is readying a thrust attack, pressing and holding L will parry thrust attacks, but not side or overhead attacks. You must watch your opponent carefully and only initiate your parry AFTER the enemy starts to attack. If you start BEFORE he readies an attack, you may parry the wrong way altogether! Now it's time for you to move on to the next room, where you'll have to defend yourself against an armed opponent. Your task is to defend yourself successfully for twenty seconds with no equipment other than a simple quarterstaff. Your quarterstaff's attacks are disabled for this tutorial, so don't worry about attacking and focus on your defence instead. Move on to the next room when you are ready to initiate the fight." },
    { VT_MOD, "en", "str_tutorial_3_msg_3", "Press and hold down L to defend yourself with your staff after your opponent starts his attack. Try to remain standing for twenty seconds. You have {reg3} seconds to go." },
    { VT_MOD, "en", "str_tutorial_3_msg_5", "Press and hold down L to defend yourself with your staff after your opponent starts his attack. Try to remain standing for twenty seconds. You have {reg3} seconds to go." },
    { VT_MOD, "en", "str_tutorial_3_msg_6", "Congratulations, you still stand despite the enemy's best efforts. The time has now come to attack as well as defend. Approach the door and press Triangle when you see the text 'Next level'." },
    { VT_MOD, "en", "str_tutorial_3_2_msg_5", "Well done! In this tutorial you have learned how to fight ably without a shield. Train hard and train well, and no one shall be able to lay a stroke on you. In the next tutorial you may learn horseback riding and cavalry combat. You can press SELECT at any time to return to the tutorial menu." },
    { VT_MOD, "en", "str_tutorial_4_msg_1", "Welcome to the fourth tutorial. In this sequence you'll learn about riding a horse and how to perform various martial exercises on horseback. We'll start by getting you mounted up. Approach the horse, and press Triangle when you see the word 'Mount'." },
    { VT_MOD, "en", "str_tutorial_4_msg_2", "While on horseback, the left stick controls your horse's movement, not your own. Ride your horse and try to follow the yellow flag around the course. When you reach the flag, it will move to the next waypoint on the course until you reach the finish." },
    { VT_MOD, "en", "str_tutorial_4_msg_4", "Draw your sword with SELECT+R and destroy the two targets. Try hitting the dummies as you pass them at full gallop -- this provides an extra challenge, but the additional speed added to your blow will allow you to do more damage. The easiest way of doing this is by pressing and holding R until the right moment, releasing it just before you pass the target." },
    { VT_MOD, "en", "str_tutorial_4_msg_7", "Congratulations, you have finished this tutorial. You can press SELECT at any time to return to the tutorial menu." },
    { VT_MOD, "en", "str_trainer_help_2", "To speak with the trainer, go near him, look at him and press Triangle when you see the word 'Talk' under his name. When you wish to leave this or any other area or retreat from a battle, you can press SELECT." },
    { VT_MOD, "en", "str_by_mouse_movement", "By right stick movement" },
    { VT_MOD, "en", "str_tutorial_training_ground_intro_message", "Walk around the training field and speak with the fighters to practice various aspects of Mount&Blade combat. You can use the left stick to move around. To talk to a character, approach him until his name appears on your screen, and then press Triangle. You can also use Triangle to pick up items, open doors and interact with objects. Press SELECT to exit the tutorial any time you like." },
    { VT_MOD, "en", "str_tutorial_training_ground_warning_shield", "You need to put down your shield first. Press SELECT+L to put down your shield." },
    { VT_MOD, "en", "str_tutorial_training_ground_warning_melee", "Press SELECT+R to equip a weapon. Pressing SELECT+R will equip the next weapon while pressing SELECT+L will equip the next shield." },
    { VT_MOD, "en", "str_tutorial_training_ground_attack_training_down", "Make a thrust attack! (Move your right stick down while pressing R)" },
    { VT_MOD, "en", "str_tutorial_training_ground_attack_training_up", "Make an overhead attack! (Move your right stick up while pressing R)" },
    { VT_MOD, "en", "str_tutorial_training_ground_attack_training_left", "Attack from left! (Move your right stick left while pressing R)" },
    { VT_MOD, "en", "str_tutorial_training_ground_attack_training_right", "Attack from right! (Move your right stick right while pressing R)" },
    { VT_MOD, "en", "str_tutorial_training_ground_archer_text_1", "Approach the {s0} and press Triangle to pick it up." },
    { VT_MOD, "en", "str_tutorial_training_ground_archer_text_3", "The size of the targeting reticule indicates your accuracy. Press and hold down R until the reticule shrinks down to its minimum size. Release R when the reticule is at its smallest. If you wait too long the reticule will expand again." },
    { VT_MOD, "en", "str_tutorial_training_ground_archer_text_4", "Press SELECT+Down to toggle first person view. First person view makes it easier to aim with ranged weapons." },
    { VT_MOD, "en", "str_tutorial_training_ground_horseman_text_1", "Go near the {s0} and press Triangle to pick it up." },
    { VT_MOD, "en", "str_tutorial_training_ground_horseman_text_2", "Approach the horse and press Triangle to mount." },
    { VT_MOD, "en", "str_press_tab_to_exit_from_town", "Press SELECT to leave now. You can press SELECT to quickly exit any location in the game." },

    /* ---------------- module dialogs (conversation.txt ids), en ---------------- */
    { VT_MOD, "en", "dlga_fighter_talk_train_attack:fighter_talk_train_attack_2", "All right. There are four principle directions for attacking. These are overhead swing, right swing, left swing and thrust. Now, I will tell you which direction to attack from and you must try to do the correct attack. ^^(Move the right stick while you press R to specify attack direction. For example, to execute an overhead attack, move the right stick up at the instant you press R. The icons on your screen will help you do the correct action.)" },
    { VT_MOD, "en", "dlga_fighter_talk_train_parry:fighter_talk_train_parry_2", "Unlike a shield, blocking with a weapon can only stop attacks coming from one direction. For example if you block up, you'll deflect overhead attacks, but you can still be hit by side swings or thrust attacks. ^^(You must press and hold down L to block.)" },
    { VT_MOD, "en", "dlga_start:fighter_parry_try_again.1", "Well that didn't go too well, did it? (Remember, you must press and hold down L to keep your block effective.) Do you want to try again?" },
    { VT_MOD, "en", "dlga_trainer_explain_defense_2:trainer_explain_defense_3", "Now. Defending yourself is easiest if you are equipped with a shield. Just block with your shield. [Hold down L to defend yourself with the shield.] In this state, you will be able to deflect all attacks that come from your front. However, you will still be open to strikes from your sides or your back." },
    { VT_MOD, "en", "dlga_trainer_explain_attack:trainer_explain_attack_2", "Good question. Attacking is the best defence, they say. A tactic many fighters find useful is taking an offensive stance and readying your weapon for attack, waiting for the right moment for swinging it. [You can ready your weapon for attack by pressing and holding down R.]" },
    { VT_MOD, "en", "dlga_trainer_explain_attack_3:trainer_explain_attack_4", "It is a good tactic, but remember that, your opponent may see that and take a defensive stance against the direction you are swinging your weapon. If that happens, you must break your attack and quickly attack from another direction [You may cancel your current attack by quickly tapping L]." },
    { VT_MOD, "en", "dlga_trainer_explain_attack_5:trainer_combat_pretalk", "Yes, selecting the direction you swing your weapon is a crucial skill. There are four main directions you may use: right swing, left swing, overhead swing and thrust. You must use each one wisely. [To control your swing direction with default controls, move the right stick in the direction you want to swing from as you press R]." },

    /* ---------------- module strings, tr (game_strings.csv ids) ---------------- */
    { VT_MOD, "tr", "str_msg_battle_won", "Savaş kazanıldı! Çıkmak için SELECT tuşuna basın..." },
    { VT_MOD, "tr", "str_tutorial_map1", "Şu anda harita modundasınız. İmleci sol analogla haritada bir yere götürüp Çarpı tuşuna basın. Grubunuz oraya gider, seçili kasabaya girer ya da seçili grubu takip eder. Grubunuz hareket etmiyor, beklemiyor ya da dinlenmiyorsa haritada zaman durur. Bir yerde beklemek için Daire tuşunu basılı tutun." },
    { VT_MOD, "tr", "str_tutorial_failed", "Yenildiniz. Ama endişelenmeyin. Talimatları dikkatle uygularsanız sonraki sefer daha başarılı olursunuz. Menüye dönüp eğitimi tekrarlamak için SELECT tuşuna basın." },
    /* The old tutorial strings are {!} (never translated): tr has no row, these are new. */
    { VT_MOD, "tr", "str_tutorial_1_msg_1", "Bu eğitimde hareket etmenin ve dövüşmenin temellerini öğreneceksiniz. Mount&Blade: Warband'da nereye baktığınızı sağ analogla, yürüyüşünüzü sol analogla yönetirsiniz. İlk göreviniz odadaki sarı bayrağı bulup üzerine gitmek. Bu eğitimden ya da oyundaki herhangi bir alandan çıkmak için istediğiniz zaman SELECT tuşuna basabilirsiniz. Şimdi sarı bayrağa gidin." },
    { VT_MOD, "tr", "str_tutorial_1_msg_2", "Güzel. Sırada silahlarla saldırmak var. Bu eğitim için size yay ve oklar, bir kılıç ve bir kalkan verildi. Silah yuvalarınızdaki silahları SELECT+R ile çekebilirsiniz. SELECT+R sonraki silahınızı, SELECT+L kalkanınızı çıkarır. Elinizde zaten kalkan varsa SELECT+L kalkanı sırtınıza alır. Şimdi bu tuşlarla kuşandığınız teçhizatı değiştirmeyi deneyin. Hazır olduğunuzda sonraki göreve geçmek için sarı bayrağa gidin." },
    { VT_MOD, "tr", "str_tutorial_1_msg_3", "Harika. Eğitimin bu bölümü yakın dövüş silahlarıyla saldırmayı anlatıyor. Elinizdeki silahla R tuşuyla saldırırsınız. Saldırıya hazırlanmak için tuşu basılı tutun, vurmak için bırakın. R tuşunu bırakmadan önce bir süre basılı tutarsanız saldırınız daha güçlü olur. Şimdi kılıcınızı çekin ve odadaki dört kuklayı parçalayın." },
    { VT_MOD, "tr", "str_tutorial_1_msg_5", "Gördüğünüz gibi odanın öbür ucunda bir okçuluk hedefi var. Sıradaki göreviniz yayınızla bu hedefe üç ok isabet ettirmek. Oku yaya takmak için R tuşunu basılı tutun, atmak için bırakın. Ekranın ortasındaki hedefleme işareti atışınızın isabetini gösterir. En iyi isabet için oku, işaret en küçük haldeyken bırakın. Şimdi hedefi vurmayı deneyin." },
    { VT_MOD, "tr", "str_tutorial_1_msg_6", "Tebrikler! Hareket etmenin ve saldırmanın temellerini öğrendiniz. Biraz pratikle kısa sürede ustalaşırsınız. İkinci eğitimde daha ileri dövüş becerilerini öğrenip silahlı rakiplerle karşılaşabilirsiniz. Eğitim menüsüne dönmek için istediğiniz zaman SELECT tuşuna basabilirsiniz." },
    { VT_MOD, "tr", "str_tutorial_2_msg_1", "Bu eğitimde kalkanla nasıl korunacağınızı ve silahlı rakiplerle nasıl dövüşeceğinizi öğreneceksiniz. Şu an elinizde bir kalkandan başka bir şey yok. Göreviniz saldırmak değil, kalkanınızla kendinizi korumak. Yan odada sizi silahlı bir rakip bekliyor. Sizi bayıltmak için elinden geleni yapacak. Siz de L tuşunu basılı tutarak kalkanınızla korunmalısınız. Rakibinizle yüzleşmek için şimdi yan odaya geçin. Bu eğitimden ya da oyundaki herhangi bir alandan çıkmak için istediğiniz zaman SELECT tuşuna basabilirsiniz." },
    { VT_MOD, "tr", "str_tutorial_2_msg_2", "Kalkanınızı kaldırmak için L tuşunu basılı tutun. Yirmi saniye ayakta kalmaya çalışın. {reg3} saniye kaldı." },
    { VT_MOD, "tr", "str_tutorial_2_msg_4", "L tuşuyla kalkanınızı kaldırıp oklardan korunun. Yirmi saniye ayakta kalmaya çalışın. {reg3} saniye kaldı." },
    { VT_MOD, "tr", "str_tutorial_2_msg_6", "Varsayılan ayarlarda Üçgen tuşu, oyun dünyasındaki nesneler ve insanlarla şiddet içermeyen etkileşim için kullanılır. Sunaktaki kılıcı almak için ona bakın ve 'Kuşan' yazısını görünce Üçgen tuşuna basın." },
    { VT_MOD, "tr", "str_tutorial_2_msg_9", "Tebrikler! Kalkanla korunmayı öğrendiniz, silahlı rakiplerle ilk dövüşünüzü de yaptınız. Biraz daha pratikle kısa sürede ünlü bir kılıç ustası olursunuz. Sonraki eğitim, Mount&Blade: Warband dövüşünün en önemli parçalarından biri olan yönlü savunmayı anlatıyor. Eğitim menüsüne dönmek için istediğiniz zaman SELECT tuşuna basabilirsiniz." },
    { VT_MOD, "tr", "str_tutorial_3_msg_1", "Bu eğitim kalkansız savuşturmayı ve savunmayı tanıtıyor. Saldırıları silahla savuşturmak, kalkanla engellemekten biraz daha zordur. Silahla korunurken yalnızca silahınızı tuttuğunuz yönden gelen saldırılara karşı korunursunuz. Yukarıyı tutuyorsanız tepeden gelen savurmaları savuşturursunuz ama saplamaları ve yandan gelen saldırıları durduramazsınız. Bu saldırılar size yine de isabet edebilir. Bu yüzden kalkansız hayatta kalmak için yönlü savunmayı öğrenmelisiniz. Alıştırmaya başlamak için şimdi gidip Üçgen tuşuyla dövüş asasını alın." },
    { VT_MOD, "tr", "str_tutorial_3_msg_2", "Varsayılan ayarda savunduğunuz yön (L tuşunu basılı tutarak), size en yakın rakibin saldırı yönüne göre belirlenir. Örneğin rakibiniz saplamaya hazırlanıyorsa L tuşunu basılı tutmak saplamaları savuşturur, ama yandan ya da yukarıdan gelen saldırıları durdurmaz. Rakibinizi dikkatle izlemeli ve savuşturmaya ancak düşman saldırmaya BAŞLADIKTAN SONRA geçmelisiniz. O saldırıya hazırlanmadan ÖNCE başlarsanız yanlış yöne savuşturabilirsiniz! Şimdi yan odaya geçme zamanı. Orada silahlı bir rakibe karşı kendinizi korumanız gerekecek. Göreviniz, basit bir dövüş asasından başka teçhizatınız yokken yirmi saniye boyunca kendinizi korumak. Bu eğitimde asanızla saldıramazsınız. Saldırmayı dert etmeyin, savunmanıza odaklanın. Dövüşe hazır olduğunuzda yan odaya geçin." },
    { VT_MOD, "tr", "str_tutorial_3_msg_3", "Rakibiniz saldırmaya başladıktan sonra asanızla korunmak için L tuşunu basılı tutun. Yirmi saniye ayakta kalmaya çalışın. {reg3} saniye kaldı." },
    { VT_MOD, "tr", "str_tutorial_3_msg_5", "Rakibiniz saldırmaya başladıktan sonra asanızla korunmak için L tuşunu basılı tutun. Yirmi saniye ayakta kalmaya çalışın. {reg3} saniye kaldı." },
    { VT_MOD, "tr", "str_tutorial_3_msg_6", "Tebrikler, düşman elinden geleni yaptı ama siz ayakta kaldınız. Artık savunmanın yanında saldırma zamanı da geldi. Kapıya yaklaşın ve sonraki bölüme geçiş yazısı görününce Üçgen tuşuna basın." },
    { VT_MOD, "tr", "str_tutorial_3_2_msg_5", "Tebrikler! Bu eğitimde kalkansız ustaca dövüşmeyi öğrendiniz. Sıkı ve doğru çalışırsanız kimse size darbe indiremez. Sonraki eğitimde ata binmeyi ve atlı dövüşü öğrenebilirsiniz. Eğitim menüsüne dönmek için istediğiniz zaman SELECT tuşuna basabilirsiniz." },
    { VT_MOD, "tr", "str_tutorial_4_msg_1", "Dördüncü eğitime hoş geldiniz. Bu bölümde ata binmeyi ve at üstünde çeşitli dövüş alıştırmalarını öğreneceksiniz. İşe ata binerek başlayalım. Ata yaklaşın ve 'At Bin' yazısını görünce Üçgen tuşuna basın." },
    { VT_MOD, "tr", "str_tutorial_4_msg_2", "At üstündeyken sol analog sizin değil, atınızın hareketini yönetir. Atınızı sürün ve parkur boyunca sarı bayrağı takip etmeye çalışın. Bayrağa ulaştığınızda bayrak, bitişe varana kadar parkurdaki sonraki noktaya geçer." },
    { VT_MOD, "tr", "str_tutorial_4_msg_4", "SELECT+R ile kılıcınızı çekin ve iki hedefi parçalayın. Kuklaları dörtnala geçerken vurmayı deneyin. Bu daha zordur ama darbenize eklenen hız daha fazla hasar vermenizi sağlar. Bunun en kolay yolu, R tuşunu doğru ana kadar basılı tutup hedefin yanından geçmeden hemen önce bırakmaktır." },
    { VT_MOD, "tr", "str_tutorial_4_msg_7", "Tebrikler, bu eğitimi bitirdiniz. Eğitim menüsüne dönmek için istediğiniz zaman SELECT tuşuna basabilirsiniz." },
    { VT_MOD, "tr", "str_trainer_help_1", "Burası bir talim alanı. Burada dövüş yeteneklerini geliştirebilirsin. Hareket etmek için sol analogu, etrafa bakmak için sağ analogu kullan." },
    { VT_MOD, "tr", "str_trainer_help_2", "Talim ustasıyla konuşmak için yanına git, ona bak ve adının altında 'Konuş' yazısını görünce Üçgen tuşuna bas. Buradan ya da başka bir yerden çıkmak veya savaştan geri çekilmek için SELECT tuşuna basabilirsin." },
    { VT_MOD, "tr", "str_by_mouse_movement", "Sağ analog hareketiyle" },
    { VT_MOD, "tr", "str_redefine_keys", "Oyun Tuşlarını Göster" },
    { VT_MOD, "tr", "str_tutorial_training_ground_intro_message", "Talim alanında gez ve dövüşçülerle konuşarak Mount&Blade dövüşünün çeşitli yönlerini çalış. Sol analogla etrafta dolaşabilirsin. Bir karakterle konuşmak için adı ekranda görünene kadar ona yaklaş ve Üçgen tuşuna bas. Üçgen tuşuyla eşyaları yerden alabilir, kapıları açabilir ve nesneleri kullanabilirsin. Talim alanından çıkmak için istediğin zaman SELECT tuşuna bas." },
    { VT_MOD, "tr", "str_tutorial_training_ground_warning_shield", "Önce kalkanını indirmen gerek. Kalkanı sırtına almak için SELECT+L tuşlarına bas." },
    { VT_MOD, "tr", "str_tutorial_training_ground_warning_melee", "Bir silah kuşanmak için SELECT+R tuşlarına bas. SELECT+R sonraki silahını, SELECT+L sonraki kalkanını kuşandırır." },
    { VT_MOD, "tr", "str_tutorial_training_ground_attack_training_down", "Saplama hamlesi yap! (R tuşuna basarken sağ analogu aşağı it)" },
    { VT_MOD, "tr", "str_tutorial_training_ground_attack_training_up", "Yukarıdan saldırı yap! (R tuşuna basarken sağ analogu yukarı it)" },
    { VT_MOD, "tr", "str_tutorial_training_ground_attack_training_left", "Soldan saldırı yap! (R tuşuna basarken sağ analogu sola it)" },
    { VT_MOD, "tr", "str_tutorial_training_ground_attack_training_right", "Sağdan saldırı yap! (R tuşuna basarken sağ analogu sağa it)" },
    { VT_MOD, "tr", "str_tutorial_training_ground_archer_text_1", "{s0}{.e} yaklaş ve almak için Üçgen tuşuna bas." },
    { VT_MOD, "tr", "str_tutorial_training_ground_archer_text_3", "Hedefleme işaretinin büyüklüğü isabetini gösterir. İşaret en küçük haline gelene kadar R tuşunu basılı tut. İşaret en küçükken R tuşunu bırak. Çok beklersen işaret yeniden büyür." },
    { VT_MOD, "tr", "str_tutorial_training_ground_archer_text_4", "Birinci şahıs görünümüne geçmek için SELECT+Aşağı tuşlarına bas. Bu görünümde menzilli silahlarla nişan almak daha kolaydır." },
    { VT_MOD, "tr", "str_tutorial_training_ground_horseman_text_1", "{s0}{.nin} yanına git ve Üçgen tuşuna basarak al." },
    { VT_MOD, "tr", "str_tutorial_training_ground_horseman_text_2", "Ata yaklaş ve Üçgen tuşuna basarak bin." },
    { VT_MOD, "tr", "str_press_tab_to_exit_from_town", "Çıkmak için SELECT tuşuna bas. Oyunda herhangi bir yerden hızlıca çıkmak için SELECT tuşuna basabilirsin." },
    { VT_MOD, "tr", "str_start_up_first_quest", "İlk görevini aldın. Görev kayıtlarına yukarı yön tuşuyla bakabilirsin." },

    /* ---------------- module dialogs, tr (dialogs.csv ids) ---------------- */
    { VT_MOD, "tr", "dlga_fighter_talk_train_attack:fighter_talk_train_attack_2", "Pekala. Dört ayrı saldırı yönü vardır: yukarıdan saldırı, sağdan saldırı, soldan saldırı ve saplama. Ben sana hangi yönden saldıracağını söyleyeceğim, sen de doğru saldırıyı yapmaya çalışacaksın. ^^(Saldırı yönünü belirlemek için R tuşuna basarken sağ analogu oynatın. Örneğin yukarıdan saldırmak için R tuşuna bastığınız anda sağ analogu yukarı itin. Ekrandaki simgeler doğru hareketi yapmanıza yardım eder.)" },
    { VT_MOD, "tr", "dlga_fighter_talk_train_parry:fighter_talk_train_parry_2", "Kalkan her yönden gelen saldırıyı durdurur. Ama kılıç ya da başka bir silahla blok yapıyorsan yalnızca blok yaptığın yönden gelen saldırıları durdurabilirsin. Mesela yukarı blok yapıyorsan tepeden savrulan darbeleri durdurursun, ama yandan savurmalar ve saplamalar yine de sana isabet edebilir.^^(Blok yapmak için L tuşunu basılı tutun.)" },
    { VT_MOD, "tr", "dlga_fighter_talk_train_parry_2:fighter_talk_train_parry_3", "Şimdi sana farklı saldırılarla geleceğim ve vurmadan önce doğru bloğu yapmanı bekleyeceğim. Doğru bloğu olabildiğince çabuk yapmaya çalış." },
    { VT_MOD, "tr", "dlga_start:fighter_parry_try_again.1", "Pekala, sanırım pek iyi gitmedi. (Unutma, bloğunun işe yaraması için L tuşunu basılı tutmalısın.) Tekrar denemek ister misin?" },
    { VT_MOD, "tr", "dlga_trainer_explain_defense_2:trainer_explain_defense_3", "Şimdi. En kolay korunma şekli kalkanla olur. Saldırıyı kalkanınla engellemen yeter. [Kalkanla korunmak için L tuşunu basılı tutun.] Bu şekilde önünden gelen bütün saldırıları savuşturabilirsin. Ama yandan ve arkadan gelen darbelere yine açık olursun." },
    { VT_MOD, "tr", "dlga_trainer_explain_attack:trainer_explain_attack_2", "Güzel soru! 'En iyi savunma saldırıdır' derler. Pek çok dövüşçünün işine yarayan bir taktik, saldırı duruşuna geçip silahını hazır tutmak ve savurmak için doğru anı beklemektir. [R tuşunu basılı tutarak silahınızı saldırıya hazırlayabilirsiniz.]" },
    { VT_MOD, "tr", "dlga_trainer_explain_attack_3:trainer_explain_attack_4", "İyi bir taktik. Ama unutma, rakibin bunu görüp silahını savurduğun yöne karşı savunmaya geçebilir. Öyle olursa saldırını kesip hızla başka bir yönden saldırmalısın [L tuşuna kısaca basarak saldırını iptal edebilirsin]." },
    { VT_MOD, "tr", "dlga_trainer_explain_attack_5:trainer_combat_pretalk", "Evet, silahını savuracağın yönü seçmek çok önemli bir beceridir. Kullanabileceğin dört ana yön var: sağdan savurma, soldan savurma, yukarıdan savurma ve saplama. Her birini akıllıca kullanmalısın. [Varsayılan kontrollerle savurma yönünü belirlemek için R tuşuna basarken sağ analogu savurmak istediğin yöne doğru it.]" },
};

/* rglKeys::get_key_description(int) names (Android key codes). The engine's own strings
 * are English-only ("Gamepad A ", "Left Bumper", ...). Mapping follows the port's input
 * layer (fndk_controls.cpp): LB/RB are SELECT+L/R in battle, triggers are plain L/R,
 * L3/R3 are SELECT+Down/Up, BACK is SELECT. The engine labels code 104 "Right Trigger"
 * and 105 "Left Trigger"; we keep its meaning (left trigger = defend = L).            */
struct vtext_key {
    int code;
    const char *en;
    const char *tr;
};

static const struct vtext_key vtext_keys[] = {
    { 4,   "SELECT", "SELECT" },
    { 19,  "D-pad Up", "Yukarı yön tuşu" },
    { 20,  "D-pad Down", "Aşağı yön tuşu" },
    { 21,  "D-pad Left", "Sol yön tuşu" },
    { 22,  "D-pad Right", "Sağ yön tuşu" },
    { 96,  "Cross", "Çarpı" },
    { 97,  "Circle", "Daire" },
    { 99,  "Square", "Kare" },
    { 100, "Triangle", "Üçgen" },
    { 102, "SELECT+L", "SELECT+L" },
    { 103, "SELECT+R", "SELECT+R" },
    { 104, "R", "R" },
    { 105, "L", "L" },
    { 106, "SELECT+Down", "SELECT+Aşağı" },
    { 107, "SELECT+Up", "SELECT+Yukarı" },
    { 108, "START", "START" },
};

#endif
