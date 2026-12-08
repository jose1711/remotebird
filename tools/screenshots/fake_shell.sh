#!/bin/sh
P='\033[1;32malice@workstation\033[0m:\033[1;34m~/projects\033[0m$ '
printf "${P}git log --oneline -4\n"
printf "\033[33m3f9c2e1\033[0m Add peer list view\n\033[33m8a41d07\033[0m Fix relay reconnect\n\033[33mc72be95\033[0m Captive portal login\n\033[33m19e0f3a\033[0m Initial import\n"
printf "${P}make test\n"
printf "cc -O2 -c src/main.c\ncc -O2 -c src/net.c\n\033[1;32mAll 42 tests passed\033[0m\n"
printf "${P}"
sleep 600
