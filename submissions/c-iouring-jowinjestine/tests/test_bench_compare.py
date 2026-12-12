import importlib.util,json,pathlib,subprocess,sys,tempfile,unittest
from unittest.mock import patch

path=pathlib.Path(sys.argv[1]);sys.argv=sys.argv[:1]
spec=importlib.util.spec_from_file_location('compare',path)
module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)

class ComparisonTests(unittest.TestCase):
    def test_alternating_order_and_failed_threshold_cleanup(self):
        calls=[]
        def fake_run(cmd,**kw):
            if cmd[0]=='ssh':
                import shlex
                data=json.loads(shlex.split(cmd[-1])[-1]);calls.append(data)
                answer=dict(pid=123,stamp='1',temp='/tmp/challenge-ab-test',binary_sha256='abc') if data['action']=='start' else dict(log='captured')
                return subprocess.CompletedProcess(cmd,0,json.dumps(answer),'')
            return subprocess.CompletedProcess(cmd,99) # threshold failure must not skip the other variant
        with tempfile.TemporaryDirectory() as temp:
            args=['compare','--server','host','--control','/control','--candidate','/candidate','--seed','/seed',
                  '--url','http://host:3000','--users','300000','--rounds','2','--output',str(pathlib.Path(temp)/'out')]
            with patch.object(sys,'argv',args),patch.object(module.subprocess,'run',side_effect=fake_run),patch.object(module.time,'sleep'):
                module.main()
            self.assertEqual([x['folder'] for x in calls if x['action']=='start'],['/control','/candidate','/candidate','/control'])
            self.assertEqual(len([x for x in calls if x['action']=='stop']),4)
            self.assertEqual(len(list((pathlib.Path(temp)/'out').glob('*.run.json'))),4)
    def test_environment_validation(self):
        self.assertEqual(module.assignments(['FRESH_FIRST=0']),{'FRESH_FIRST':'0'})
        for value in ['HOST=bad','SQLITE_PATH=/seed','noequal','BAD-NAME=1']:
            with self.assertRaises(ValueError):module.assignments([value])
    def test_embedded_remote_compiles(self):
        compile(module.REMOTE,'remote','exec')

unittest.main()
