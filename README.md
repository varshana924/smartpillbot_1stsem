# smartpillbot_1stsem
iot enabled smart pill medicine  bottle
## Abstract

The **IoT-Enabled Smart Pill Bottle for Medicine Reordering** is a smart medicine storage and monitoring system designed to help users keep track of their medicine quantity and identify when supplies are running low. The system uses an **ESP32 microcontroller**, a **1 kg load cell**, and an **HX711 amplifier module** to measure the weight of the medicine stored inside the bottle.

The collected weight data is processed to estimate the remaining medicine quantity using the average weight of an individual tablet. The system also supports manual quantity entry, providing an alternative method of tracking medicine stock. A web-based dashboard developed using **HTML, CSS, and JavaScript** displays the live weight, estimated quantity, stock status, and historical records. When the medicine quantity reaches a predefined low-stock threshold, the dashboard indicates that the stock needs replenishment and provides an option to navigate to an external website for reordering.

The project combines embedded systems, sensor-based measurement, and web technologies to demonstrate an affordable approach to medicine inventory monitoring. It aims to reduce the effort involved in manually tracking medicine supplies and make the replenishment process more convenient. The prototype focuses on quantity monitoring and reorder assistance; it does not verify medicine consumption or automatically place pharmacy orders.

**Technologies Used:** ESP32, Load Cell, HX711, C++, HTML, CSS, JavaScript, Wi-Fi.
