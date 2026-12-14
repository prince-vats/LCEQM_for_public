"""
EQM server: receives records from the stations and stores them in InfluxDB.

Routes (both take one record as the plain-text request body):
  POST /upload   a record sent right after it was measured
  POST /sync     a record sent later from the station's queue (stored with source=sync)

Record format (one line, comma-separated):
  STATION_ID,YYYY-MM-DD HH:MM:SS,<one value per name in FIELDS>
  A value that could not be measured is sent as NaN (or left empty) and is not stored.

Replies:
  200  stored
  400  malformed record: the station drops it instead of sending it again
  403  wrong or missing station key (when STATION_KEY is set)
  500  could not store: the station keeps the record and tries again later

Settings (environment variables, or a .env file next to this one; see .env.example):
  INFLUXDB_URL, INFLUXDB_TOKEN, INFLUXDB_ORG, INFLUXDB_BUCKET
  STATION_KEY                 must match the firmware's STATION_KEY (header X-Station-Key); empty = no check
  FIELDS                      comma-separated field names, in the same order as the firmware's FIELD_NAMES
  DEVICE_UTC_OFFSET_MINUTES   offset of the stations' clock from UTC (e.g. 330 for UTC+05:30)
  MEASUREMENT                 InfluxDB measurement name (default: readings)

Serve it over HTTPS (for example behind a reverse proxy); the stations send records with HTTPS.
"""
import hmac
import math
import os
import re
from datetime import datetime, timedelta, timezone

from flask import Flask, jsonify, request
from influxdb_client import InfluxDBClient, Point
from influxdb_client.client.write_api import SYNCHRONOUS

try:                                          # settings from a .env file next to this one, if present
    from dotenv import load_dotenv
    load_dotenv(os.path.join(os.path.dirname(os.path.abspath(__file__)), '.env'))
except ImportError:
    pass

DEFAULT_FIELDS = 'pm1,pm2_5,pm10,co2,co,voc,temperature,humidity,wind_speed,noise'
FIELDS = [f.strip() for f in os.environ.get('FIELDS', DEFAULT_FIELDS).split(',') if f.strip()]
STATION_KEY = os.environ.get('STATION_KEY', '')
DEVICE_TZ = timezone(timedelta(minutes=int(os.environ.get('DEVICE_UTC_OFFSET_MINUTES', '0'))))
MEASUREMENT = os.environ.get('MEASUREMENT', 'readings')
BUCKET = os.environ.get('INFLUXDB_BUCKET', '')
ORG = os.environ.get('INFLUXDB_ORG', '')
STATION_ID = re.compile(r'^[A-Za-z0-9_-]{1,32}$')
MAX_BODY = 4096

app = Flask(__name__)
client = InfluxDBClient(url=os.environ.get('INFLUXDB_URL', 'http://localhost:8086'),
                        token=os.environ.get('INFLUXDB_TOKEN', ''), org=ORG)
write_api = client.write_api(write_options=SYNCHRONOUS)


class BadRecord(ValueError):
    pass


def parse(text):
    """(station, time in UTC, {field: value}) from one record line; BadRecord if malformed."""
    parts = [p.strip() for p in text.strip().split(',')]
    if len(parts) != 2 + len(FIELDS):
        raise BadRecord(f'expected {2 + len(FIELDS)} values, got {len(parts)}')
    station, stamp = parts[0], parts[1]
    if not STATION_ID.match(station):
        raise BadRecord('station id')
    try:
        when = datetime.strptime(stamp, '%Y-%m-%d %H:%M:%S').replace(tzinfo=DEVICE_TZ).astimezone(timezone.utc)
    except ValueError:
        raise BadRecord('timestamp')
    values = {}
    for name, raw in zip(FIELDS, parts[2:]):
        if raw == '' or raw.lower() == 'nan':
            continue
        try:
            v = float(raw)
        except ValueError:
            raise BadRecord(f'value of {name}')
        if math.isfinite(v):
            values[name] = v
    return station, when, values


def receive(source):
    if STATION_KEY and not hmac.compare_digest(request.headers.get('X-Station-Key', '').encode(), STATION_KEY.encode()):
        return jsonify({'error': 'station key'}), 403
    body = request.get_data(cache=False)[:MAX_BODY]
    try:
        station, when, values = parse(body.decode('utf-8', 'replace'))
    except BadRecord as e:
        return jsonify({'error': f'malformed record: {e}'}), 400
    point = Point(MEASUREMENT).tag('station', station).tag('source', source).time(when)
    for name, v in values.items():
        point = point.field(name, v)
    if not values:
        point = point.field('empty', 1)          # keeps the record's time even when nothing was measured
    try:
        write_api.write(bucket=BUCKET, org=ORG, record=point)
    except Exception as e:                        # storage problem: the station tries again later
        app.logger.error('could not store a record from %s: %s', station, e)
        return jsonify({'error': 'storage'}), 500
    return jsonify({'ok': True}), 200


@app.route('/upload', methods=['POST'])
def upload():
    return receive('upload')


@app.route('/sync', methods=['POST'])
def sync():
    return receive('sync')


if __name__ == '__main__':
    app.run(host=os.environ.get('HOST', '127.0.0.1'), port=int(os.environ.get('PORT', '5000')))
