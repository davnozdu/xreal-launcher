## DP link off in the portal

In the Pilot-free DP host mode the launcher now drops the DisplayPort hot-plug line (HPD) while its menu or an app from the menu is on screen. The host removes the display and stops sending video, the glasses' DP video clock stops, and the CPU policy sees no DP signal. The USB-C alt mode and USB2 stay connected.

Enter to DP and AirMouse raise HPD again and wait up to 8 s for the picture; on a Mac it returns in about 2 s, without a reboot.

While HPD is low, the receiver's `fps` attribute is covered by a RAM file reading 0, because reading it with the video clock stopped is unsafe. Set `dp_link_off=0` in `/usrdata/xreal_launcher.conf` to keep the link up.

Tested with a Mac host. Phone hosts are not tested yet.
