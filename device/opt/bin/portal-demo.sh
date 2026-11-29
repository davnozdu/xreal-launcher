#!/bin/sh
# Демонстрационная карточка: пишет строку в лог и ждёт нажатия.
B=/usrdata/opt
echo "portal demo: $(date 2>/dev/null || echo now)" >> $B/var/log/portal.log
sleep 2
