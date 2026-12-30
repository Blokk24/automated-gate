<h2>Automated gate system</h2>
This project is a software for an automatic barrier gate system. The system has two esp32 microcontrollers, an external python server and a client android smartphone. 
The project was created as an alternative to expensive automation systems and is an affordable and convenient solution for small and medium-sized organizations. It is implied that the microcontroller performs work with peripherals and communicates with the server via Wi‑Fi; the server processes the data from the microcontroller and returns its decision. The microcontroller and the server can operate autonomously, and the application is the main tool for managing the system for the user. The system uses the HTTP protocol with AES‑GCM encryption.

The project is on hold. It has not been closed, but it has been brought to a logical checkpoint where it is capable of:
- recognizing car license plates
- opening the passage using a servo drive
- sending data (such as an image from a camera) to the application and receiving commands from it
- saving, displaying, and modifying service information (reports, settings, whitelist) via the mobile app

File structure:
- module-cam.ino - is C++ code for esp32-cam module
- module-servo.ino - is C++ code for esp32 module connected to servo
- http_gate_server.py - is python code for external server
- recognition.py - is additional python code for external server 
- best.pt - is YOLOv11 neural network weights 
- GateController.rar - is an archive with Java code for Android app
- GateController.apk - is a working build of the Android application

The connection scheme is shown below:
![connection scheme](https://github.com/Blokk24/automated-gate/blob/main/scheme.png?raw=true)

To verify the software’s functionality, a prototype was developed, which is shown in the picture below::
![protoype photo](https://github.com/Blokk24/automated-gate/blob/main/prototype.png?raw=true)
