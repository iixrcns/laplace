import { lazy, Suspense } from 'react';
import { Navigate, Route, Routes } from 'react-router-dom';
import { useAuth } from './lib/auth';
import { visibleNav } from './lib/roles';
import { Layout } from './components/Layout';
import { Loading } from './components/common';
import { LoginPage } from './pages/Login';
import { DatasetsPage } from './pages/owner/Datasets';
import { CreateDatasetPage } from './pages/owner/CreateDataset';
import { DatasetDetailPage } from './pages/owner/DatasetDetail';
import { ExplorePage } from './pages/analyst/Explore';
import { HistoryPage } from './pages/analyst/History';
import { TokensPage } from './pages/analyst/Tokens';
import { ApprovalsPage } from './pages/dpo/Approvals';
import { AuditPage } from './pages/dpo/Audit';
import { OrgsPage } from './pages/admin/Orgs';
import { UsersPage } from './pages/admin/Users';
import { ClusterPage } from './pages/admin/Cluster';

// Monaco is heavy: load it only when the SQL console is opened.
const SqlConsolePage = lazy(() => import('./pages/analyst/SqlConsole'));

function Home() {
  const { me, orgId } = useAuth();
  const first = visibleNav(me, orgId)[0];
  return first ? <Navigate to={first.to} replace /> : null;
}

export function App() {
  const { ready, me } = useAuth();
  if (!ready) return <Loading />;
  if (!me) {
    return (
      <Routes>
        <Route path="*" element={<LoginPage />} />
      </Routes>
    );
  }
  return (
    <Suspense fallback={<Loading />}>
      <Routes>
        <Route element={<Layout />}>
          <Route index element={<Home />} />
          <Route path="datasets" element={<DatasetsPage />} />
          <Route path="datasets/new" element={<CreateDatasetPage />} />
          <Route path="datasets/:id" element={<DatasetDetailPage />} />
          <Route path="explore" element={<ExplorePage />} />
          <Route path="console" element={<SqlConsolePage />} />
          <Route path="history" element={<HistoryPage />} />
          <Route path="tokens" element={<TokensPage />} />
          <Route path="approvals" element={<ApprovalsPage />} />
          <Route path="audit" element={<AuditPage />} />
          <Route path="admin/orgs" element={<OrgsPage />} />
          <Route path="admin/users" element={<UsersPage />} />
          <Route path="admin/cluster" element={<ClusterPage />} />
          <Route path="*" element={<Navigate to="/" replace />} />
        </Route>
      </Routes>
    </Suspense>
  );
}
