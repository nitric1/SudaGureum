"""Check scoped conversation-ID pages in a definitive mixed archive fixture."""
import argparse
from contextlib import closing
import json
from pathlib import Path
import sqlite3
import subprocess
import tempfile
import time
from archive_schema import current_archive_schema
from fixture_helpers import connect,transaction,profile,ensure_channel,ensure_peer,insert_message
from stage1_integration import check

def read(reader,directory,keys,before=None,missing=False):
    command=[str(reader),keys[0],keys[1],str(keys[2])]
    if before is not None:command.append(str(before))
    result=subprocess.run(command,cwd=directory,capture_output=True,timeout=8)
    if missing:
        check(result.returncode!=0,"Foreign or missing conversation unexpectedly resolved");return None
    check(result.returncode==0,result.stderr.decode(errors="replace"))
    return json.loads(result.stdout.decode("utf-8"))

def archive_case(reader,directory):
    data=directory/"Data";data.mkdir();archive=data/"Archive.db";db=connect(archive)
    expected=[];same_second=int(time.time())-100;next_id=2**31
    try:
        db.executescript("BEGIN IMMEDIATE;\n"+current_archive_schema()+"\nCOMMIT;")
        with transaction(db):
            profile(db,"owner","network",1);profile(db,"other user","network",1);profile(db,"owner","other server")
            first=ensure_channel(db,"owner","network","#history");keys=("owner","network",first)
            others=[("other user","network",ensure_channel(db,"other user","network","#history")),
                    ("owner","other server",ensure_channel(db,"owner","other server","#history")),
                    ("owner","network",ensure_channel(db,"owner","network","#other")),
                    ("owner","network",ensure_peer(db,"owner","network","Peer","rfc1459"))]
            for index in range(11):
                next_id+=5;message=f"message {index:02}"
                insert_message(db,keys,message,idx=next_id,stamp=same_second)
                expected.append([same_second,"Sender",5,message,next_id])
                for scope,kind in [(keys,4)]+[(scope,5) for scope in others]:
                    next_id+=1;insert_message(db,scope,"excluded",idx=next_id,stamp=same_second,log_type=kind)
    finally:db.close()
    original=read(reader,directory,keys);check(original["messages"]==expected[-3:],original)
    with closing(sqlite3.connect(archive)) as db:
        stored=db.execute("SELECT logTime,nickname,logType,message,idx FROM Log WHERE conversationId=? ORDER BY idx",(first,)).fetchall()
    check(original["range"]==original["recent"]==[list(row[:-1]) for row in stored],original)
    check(original["rangeIds"]==original["recentIds"]==[row[-1] for row in stored],original)
    with closing(connect(archive)) as db:
        with transaction(db):
            for stamp,message in ((same_second-50,"arrived with earlier time"),(int(time.time())+3600,"arrived with future time")):
                next_id+=5;insert_message(db,keys,message,idx=next_id,stamp=stamp)
    page=original["messages"];complete=list(page);sizes=[len(page)]
    while page:
        page=read(reader,directory,keys,page[0][-1])["messages"];sizes.append(len(page));complete=page+complete
    check(complete==expected and sizes==[3,3,3,2,0],(complete,sizes))
    check(read(reader,directory,keys,1)["messages"]==[],"Boundary before first row returned data")
    check(read(reader,directory,keys,2**63-1)["messages"]==read(reader,directory,keys)["messages"],"Maximum boundary changed latest order")
    refreshed=read(reader,directory,keys)["messages"]
    check([row[3] for row in refreshed]==[expected[-1][3],"arrived with earlier time","arrived with future time"],refreshed)
    check(read(reader,directory,keys,expected[0][-1])["messages"]==[],"Oldest ID included again")
    private=read(reader,directory,others[-1])
    check(private["messages"] and all(row[3]=="excluded" for row in private["messages"]),private)
    check(private["gaps"]==[],"Peer acquired channel collection gaps")
    for invalid in (("missing user",keys[1],first),(keys[0],"missing server",first),(keys[0],keys[1],2**63-1)):
        read(reader,directory,invalid,missing=True)
    subprocess.run([str(reader),keys[0],keys[1],str(keys[2]),"--check-echo-replay"],
                   cwd=directory,check=True,capture_output=True,timeout=8)
    print("PASS: scoped IDs, mixed kinds, sparse paging, metadata, clocks and foreign ownership rejection")
def main():
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument("archive_reader",type=Path);args=parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suda-archive-id-") as temporary:archive_case(args.archive_reader.resolve(),Path(temporary))
if __name__=="__main__":main()
