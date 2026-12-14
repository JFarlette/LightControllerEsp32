# Light Controller Product Requirements

## Introduction

The goal is to create a program to run on a NodeMCU-32S MCU that will control a relay that is connected to a series of outdoor lights.
The MCU will be responsible for turning the lights on and off according to a schedule.  The schedule can include arbitrary on and off times as well as sunrise and sunset times that adjust throughout the year as the days get longer and shorter.  Alternatively, there will be a Manual mode where the lights can be turned off or on on demand.

## Persistence and Initial State

Persist the following using ESP32 non-volatile storage:

- Mode
- State
- DailySchedulePrototype
- LongestDayOfYear
- ShortestDayOfYear
- Wi-Fi access-point configuration

The RTC battery supplies persistence for the RTC date and time.  On first boot or after a settings reset, use Automatic mode and a default schedule containing:

- On at 5:30am and Off at Sunrise+15
- On at Sunset-15 and Off at 12:30am

The 12:30am OffTime is earlier than its associated Sunset OnTime, so the resulting OffTime is on the following day.

## External Components

A relay will be connected to D13 which will switch the lights on and off based on the state of the pin.  When pulled high the relay will switch to the on state; when pulled low, the relay will switch to the off state.

The ESP32's built-in LED is connected to pin 2.  Its state should mimic the state of D13.  When D13 is high, the LED should be on.  When D13 is low, the LED should be off.  This will allow the user to see if the lights are on or off by looking at the ESP32 LED.

There will be a ZS-042 RTC module using the DS3231 chip.  Connect its I2C interface to SDA=GPIO21 and SCL=GPIO22, with I2C address 0x68.  Connect VCC and GND as appropriate.  Documentation can be found here:
<https://docs.cirkitdesigner.com/component/957beab0-c127-8e8e-6d32-4ce97d53e9eb/zs-042-rtc-modulea>

## Types, Data structures, and Objects

### Mode

Mode has two possible values:

- Automatic - the lights are switched on and off automatically by a schedule
- Manual - the lights are switched on and off by the user pressing a button

### State

State has two possible values:

- On - the lights are on
- Off - the light are off

The state of pin D13 should track the value of State.  When State is On, D13 should be pulled high.  When State is Off, D13 should be pulled low.

### EventTimePrototype

EventTimePrototype is a time string indicating when an event should occur.  Can be an absolute clock time or a constant for a calculated time.  
Both 12 and 24-hour clock times should be supported.  For 12-hour clock times, AM can be specified by "AM", "am", "A", or "a".  PM is similar.

Supported constants are:

- Sunrise - the event should occur at the calculated time of the sunrise for the day
- Sunset - similarly for sunset
- Sunrise and Sunset may each have an optional signed whole-minute offset, written
  directly after the constant (for example, `Sunset+30` or `Sunrise-10`).
  Positive offsets occur after the solar event and negative offsets occur before it.
  Fractional-minute offsets are not supported. An omitted offset is zero.
  Offsets are applied to the calculated solar time; if the adjusted event crosses
  midnight, it occurs on the corresponding adjacent calendar day.
The constants should be compared ignoring case for maximum input flexibility.

### EventTime

An EventTimePrototype instantiated for a specific date and time.

### LightSchedulePrototype

LightSchedulePrototype - composed of two EventTimePrototype properties:

- OnTime: the event time the lights should be turned on
- OffTime: the event time the lights should be turned off

If OffTime is before OnTime, it normally means the light should be turned off at the specified time on the next day. A Sunrise OffTime that is earlier than OnTime is treated as next-day sunrise when OnTime is at or after that date's sunset; otherwise, the schedule is skipped for that date.

### LightSchedule

LightSchedule is a LightSchedulePrototype instantiated for a specific date.

- Date: the date of the On event
- OnTime: the EventTime the light should be turned on. If the OnTime property in the LightSchedulePrototype was Sunrise or Sunset, the OnTime should contain that solar time for Date adjusted by its optional offset.
- OffTime: the EventTime the light should be turned off. If the OffTime property in the LightSchedulePrototype was Sunrise or Sunset, the OffTime should contain that solar time for Date adjusted by its optional offset.
If OffTime resolves before OnTime, its date will be one day later than Date. A Sunrise OffTime that resolves before OnTime is next-day sunrise for an interval starting at or after sunset; otherwise, that day's schedule is skipped.

### DailySchedulePrototype

DailySchedulePrototype - a list composed of 0 or more LightSchedulePrototype objects.  

- If there are 0 LightSchedulePrototype objects in the list, the lights are never turned on in Automatic mode.  
- If there is only one, the light should be turned on and off at the specified times. If the off time resolves before the on time it normally means the light should be turned off at the specified time of the next day. A Sunrise OffTime that resolves before OnTime is next-day sunrise when OnTime is at or after sunset; otherwise, that day's schedule is skipped.
- If there are more than one LightSchedule objects and their time spans do not overlap then the light will be turned on and off once for each LightSchedule in a 24 hour period.  
- If two or more LightSchedulePrototype object time spans overlap or are adjacent, merge them into one timespan.  The light will be turned on at the earliest OnTime value and off at the latest OffTime value.

### DailySchedule

DailySchedule is a list of LightSchedule objects. It is instantiated from DailySchedulePrototype for a specific date. The Off event of the last LightSchedule may be the day after Date if the LightSchedulePrototype specified an OffTime that resolves earlier than OnTime, including a Sunrise OffTime for a schedule starting at or after sunset.

- Date: the date of the earliest LightSchedule OnTime property.

### CurrentDateAndTime

CurrentDateAndTime is a date and time object representing the current date and time as reported by the RTC module.

### DayOfYear object

DayOfYear object will have the following properties:

- Month: a number between 1 and 12 representing the month
- Day: a number between 1 and 31 representing a day of the month.  The maximum value must be valid the specified month.  Leap years can be ignored for the month of February so can assume it will only ever have maximum 28 days.
- Sunrise: the time of day that the sun will rise on the specified day of the year
- Sunset: the time of day that the sun will set on the specified day of the year

### LongestDayOfYear

LongestDayOfYear is an instance of a DayOfYear object representing the longest day of the year.  Default values will be:

- Month: 6
- Day: 21
- Sunrise: 5:06am
- Sunset: 9:21pm

### ShortestDayOfYear

ShortestDayOfYear is an instance of a DayOfYear object representing the shortest day of the year.  Default values will be:

- Month: 12
- Day: 21
- Sunrise: 9:04am
- Sunset: 5:15pm

## Calculating Sunrise and Sunset for a specific day

To calculate the sunrise and sunset times for a specific day, a sine wave function should be used to interpret the times between the longest day and shortest day of the year.  The peak and trough between the sunrise and sunset waves on the longest and shortest days of the year should be 180 degrees apart.  

The June 21 sunrise/sunset values are the longest-day anchor and the December 21 values are the shortest-day anchor.  Use a sinusoidal interpolation across the year, with sunrise and sunset offset by 180 degrees, and preserve all configured values in local time.  A UTC offset is not required.  Leap days may be ignored.

## Automatic Scheduling Algorithm

When Mode is switched to Automatic, a scheduling function should begin controlling the State object based on the configured schedule and the current date and time.

Schedules must be merged by calendar-day event spans:

- Sort spans by instantiated OnTime.
- Merge spans that overlap or are adjacent.
- Preserve a next-day OffTime as part of the prior span.
- Do not start a later span while a merged span is active.
- The result's OnTime is the earliest OnTime in the merged set and the result's OffTime is the latest OffTime in the merged set.

If there are no LightSchedulePrototype objects in the DailyLightSchedulePrototype then there is nothing to do.  The lights are never turned on.

If there is at least one LightSchedulePrototype object in the DailySchedulePrototype, the first step should be to compact the LightSchedulePrototype list into the minimum number of LightSchedulePrototype objects.  Overlapping or adjacent LightSchedulePrototype objects should be combined into a single object that represents the earliest on time and latest off time.

Once the LightSchedulePrototype list has been compacted, the DailySchedulePrototype should be instantiated into a DailySchedule object for the current date.

Once the DailySchedule is known for the current date, the desired current state of the lights can be calculated by comparing the LightSchedule objects to the current date and time.  Once the desired state is determined the State object should be set to the correct state and the lights as a result turned on or off if necessary.

The scheduling algorithm should then determine the next event time in the DailySchedule and wait for that event time.  When it is reached, it should update the State object based on the schedule.  This process should continue until midnight.  At midnight when the date increments, the DailySchedule should be instantiated for the next day and the scheduling loop should continue for the next day.  If a Sunrise OffTime resolves before its OnTime, treat it as next-day sunrise when OnTime is at or after sunset; otherwise, skip the LightSchedule for that date.

If the DS3231 RTC is unavailable or returns an invalid date/time, set State to Off, set D13 low, set the built-in LED low, and display an RTC error on the Main page. The controller should retry RTC initialization or reads and resume automatic scheduling when valid time becomes available. Sunrise and Sunset schedule entries are resolved using the solar time for their prototype date and then adjusted by the specified signed whole-minute offset.

## User Interface

The MCU will host a Wi-Fi access point that serves a web interface.  The fixed access-point settings are:

- SSID: `LightController`
- Password: `LightController123`

There will be 4 pages:

- Main
- Manual
- Automatic
- Configuration

### Main Page

Will have a header that says "Main"

The Main page will show:

- the current date and time in the format: YYYY / MM / DD HH:MM [am/pm] if the RTC is available.  For example, `2026 / 12 / 12 8:17 pm`
- the current mode of either Manual or Automatic.  For example: `Mode: Automatic`
- the current state of the lights of either Off or On.  For example: `Lights: Off`
- if the current mode is Automatic, a summary of the next event should be displayed.  If it the time is based on sunrise or sunset that should be included.  For example, `Lights: On at: 4:45 pm (sunset)`
- if the RTC is unavailable or invalid, an `RTC Error` label instead of a valid date/time

It will have 3 buttons:

- Manual - will switch to the Manual page
- Automatic - will switch to the Automatic page
- Configuration - will switch to the Configuration page

#### Main Page Wireframe

Main

-------
2026 / 08 / 13 - 11:34am

Mode: Automatic

Lights: Off

[Manual]

[Automatic]

[Configuration]

### Manual Page

Will have a header that says "Manual"

Manual page will show the current state of the light in a label.  For example: Lights: On

Will have two buttons:

- Light Toggle - a button that is initially labeled the opposite of the current state of the lights.  When pressed will:
  - set the mode to Manual
  - flip the state of the lights
  - set the label of the button to the opposite of the state of the lights
- Back - will return back to the Main page.  Does not alter the state of the lights or the mode.

#### Manual Page Wireframe

Manual

-------

Lights: On

[On]

[Back]

### Automatic Page

Will have a header that says "Automatic"

Will have a table titled "Daily Light Schedule" that shows the current DailySchedulePrototype object with one row for each LightSchedulePrototype object.
The table will have three columns:

1) The first column will have:
    - in the header row an Add button (+) to add a new light schedule row
    - in each light schedule row a Delete button (-) to delete the light schedule row
2) The second column will have the state of each light schedule event - either On or Off
3) The third column will have the times of each light schedule event

Each On/Off row represents one side of a LightSchedulePrototype.  Add (+) appends a new On row followed by a new Off row, both initially set to `12:00am`.  Times are edited inline using separate hour, minute, and AM/PM controls or a 12-hour time input. The time controls may select `Sunrise` or `Sunset` instead of a clock time, optionally followed by a signed whole-minute offset (for example, `Sunset+30` or `Sunrise-10`). Fractional offsets are invalid. Changes remain local to the page until Start Schedule or a confirmed Back action. Invalid or incomplete times must be highlighted and must not be saved.

At the botton of the page will be two buttons:

- Start Schedule - saves the schedule to the DailySchedulePrototype object; sets the Mode to Automatic; initiates the Automatic scheduling algorithm; returns to Main page.
- Back - if the daily schedule has been modified confirms the user wants to abandon the changes;  If confirmed leaves Mode unchanged and DailySchedulePrototype unchanged and returns to Main page.

#### Automatic Page Wireframe

Automatic

-------

|     |**Daily Light Schedule**|          |
|-----|------------------------|----------|
| [+] |  State                 |  Time    |
| [-] |  On                    |  Sunset  |
|     |  Off                   |  12:30am |
| [-] |  On                    |  5:30am  |
|     |  Off                   |  Sunrise |

[Start Schedule]

[Back]

### Configuration Page

Will have a header that says "Configuration"

Will have a section to edit the current date and time.  Initially will show the value of the CurrentDateAndTime object.

Will have a section to edit information about the longest day of the year.  Initially will show the values in the LongestDayOfYear object.

Will have a section to edit information about the shortest day of the year.  Initially will show the values in the ShortestDayOfYear

At the bottom of the page will be two buttons:

- Set - Will update the CurrentDateAndTime, LongestDayOfYear, and ShortestDayOfYear objects from the currently displayed values.
- Back - if the displayed values have been modified confirms the user wants to abandon the changes;  If confirmed leaves the configuration objects unchanged and returns to Main page.

#### Configuration Page Wireframe

Configuration

-------
**Current Date & Time:**

Year: [2026] Month: [09] Day: [23]

Time: [11]:[34] [am|pm]

**Longest Day:**

Month: [06] Day: [21]

Sunrise: [5]:[06] am

Sunset: [9]:[21] pm

**Shortest Day:**

Month: [12] Day: [21]

Sunrise: [9]:[04] am

Sunset: [5]:[15] pm

[Set]

[Back]

## Framework Choice

Platform.IO supports two frameworks for the NodeMCU-32S board:

- Arduino
- ESP-IDF

Use the Arduino framework.  It provides the required I2C, Wi-Fi access-point, web-server, GPIO, LED, timer, and ESP32 non-volatile-storage capabilities while minimizing implementation complexity for this program.
