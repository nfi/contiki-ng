#!/bin/bash

# Contiki directory
CONTIKI=$1

# Simulation file
BASENAME=$2

# Destination IPv6
IPADDR=$3

# Time allocated for convergence
WAIT_TIME=$4

# Payload len. Default is ping6's default, 56.
PING_SIZE=${5:-56}

# Inter-ping delay. Default is ping6's default, 1s.
PING_DELAY=${6:-1}

# ICMP request-reply count
COUNT=5

# Connect to the simulation
echo "Starting native border-router"
make -C $CONTIKI/examples/rpl-border-router -B connect-router-cooja TARGET=native &
MPID=$!
# Wait until the network has formed, at most WAIT_TIME seconds.
printf "Waiting for network formation (at most %d seconds)\n" "$WAIT_TIME"
DEADLINE=$((SECONDS + WAIT_TIME))
until ping6 $IPADDR -c 1 -s $PING_SIZE > /dev/null 2>&1; do
  [ $SECONDS -lt $DEADLINE ] || break
  sleep 2
done
printf "Waited %d seconds\n" $((SECONDS + WAIT_TIME - DEADLINE))

# Do ping
ping6 $IPADDR -c $COUNT -s $PING_SIZE -i $PING_DELAY
STATUS=$?

echo "Closing nbr"
kill $MPID

if [ $STATUS -eq 0 ]; then
  exit 0
else
  exit 1
fi
