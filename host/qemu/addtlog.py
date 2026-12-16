p='hw/misc/p0_qemud_service.cpp'
s=open(p,encoding='utf-8').read()
s=s.replace('''        if (mEnabledMask != 0) {
            p0_qemud_timer_start(mDelayMs);
        }
    }

private:''','''        qlog("[qemud] sensors tick mask=%x queued=%zu", mEnabledMask,
             mOut.size());
        if (mEnabledMask != 0) {
            p0_qemud_timer_start(mDelayMs);
        }
    }

private:''')
open(p,'w',encoding='utf-8',newline='').write(s)
print('ok')
