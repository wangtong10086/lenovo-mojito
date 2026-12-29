# Lenovo Keyboard Pack For Yoga Tab (17EF:62DA) — captured live from TB522FU
# lenovo_kb_touchpad_init reports ABS_MT_POSITION_X=0..3211, ABS_MT_POSITION_Y=0..1879
# with resolution=0. Provide calibrated physical resolution (~120mm x 70mm -> 26.8 counts/mm)
# so libgestures uses accurate mm/s acceleration curves on the 3840x2560 @ 400dpi panel.
device.internal = 0
device.lenovo_type = touchpad
touch.resolution.x = 26.8
touch.resolution.y = 26.8
# libgestures otherwise suppresses up to the first 75 ms / 5.5 mm of
# *every* new finger. Retain a four-count noise floor and apply a short,
# distance-limited filter only while pressing the physical switch.
gestureProp.Wiggle_Timeout = 0.0
gestureProp.Wiggle_Button_Down_Timeout = 0.035
gestureProp.Wiggle_Max_Distance = 1.4
gestureProp.One_Finger_Click_Wiggle_Timeout = 0.0
gestureProp.Move_Report_Distance = 0.15
# Tap-to-click otherwise consumes the first 2 mm even after the wiggle
# filter has accepted a move. 13 counts of drift still qualify as a tap.
gestureProp.Tap_Move_Distance = 0.50
# A new stroke after lifting the only pointing finger or both scroll fingers
# should not lose the first 200 ms. Keep the longer single-finger-remaining
# scroll and click release guards.
gestureProp.Pointer_Restart_Timeout = 0.025
gestureProp.Scroll_Restart_Timeout = 0.025
# Ergonomic bottom-right right-click zone for the 119.8mm x 70.1mm clickpad (~40% x 40%).
gestureProp.Button_Right_Click_Zone_Width = 48.0
gestureProp.Button_Right_Click_Zone_Height = 28.0
